#include "lsm/compaction.h"

#include <algorithm>
#include <cassert>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/file_util.h"
#include "lsm/filename.h"
#include "lsm/iterator.h"

namespace lsm {
namespace {

// Writes the outputs of one compaction. Files are removed on destruction unless
// Release() is called.
class OutputWriter {
 public:
  OutputWriter(const CompactionOptions& options, int level,
               VersionSet* versions)
      : options_(options), level_(level), versions_(versions) {}

  ~OutputWriter() {
    if (released_) {
      return;
    }
    builder_.reset();
    for (const FileMetaData& f : files_) {
      const std::string path = Path(f);
      // Best effort: recovery removes whatever is left.
      static_cast<void>(RemoveFileIfExists(TempFileName(path)));
      static_cast<void>(RemoveFileIfExists(path));
    }
  }
  OutputWriter(const OutputWriter&) = delete;
  OutputWriter& operator=(const OutputWriter&) = delete;

  Status Add(std::string_view internal_key, std::string_view value) {
    // Versions of one user key must stay in one file.
    if (builder_ != nullptr &&
        builder_->file_size() >= options_.target_file_size &&
        ExtractUserKey(internal_key) !=
            ExtractUserKey(builder_->largest_key())) {
      Status s = FinishFile();
      if (!s.ok()) {
        return s;
      }
    }
    if (builder_ == nullptr) {
      FileMetaData& f = files_.emplace_back();
      f.level = level_;
      f.file_number = versions_->NewFileNumber();
      Status s = SSTableBuilder::Create(TempFileName(Path(f)), options_.table,
                                        &builder_);
      if (!s.ok()) {
        return s;
      }
    }
    return builder_->Add(internal_key, value);
  }

  // Finishes every file and moves it to its final name, durably.
  Status Finish() {
    Status s = builder_ != nullptr ? FinishFile() : Status::OK();
    for (const FileMetaData& f : files_) {
      if (s.ok()) {
        s = RenameFile(TempFileName(Path(f)), Path(f));
      }
    }
    if (s.ok() && !files_.empty()) {
      s = SyncDirectory(versions_->dir());
    }
    return s;
  }

  void Release() noexcept { released_ = true; }
  [[nodiscard]] const Version::Files& files() const noexcept {
    return files_;
  }

 private:
  [[nodiscard]] std::string Path(const FileMetaData& f) const {
    return SSTableFileName(versions_->dir(), f.file_number);
  }

  Status FinishFile() {
    Status s = builder_->Finish();
    FileMetaData& f = files_.back();
    f.file_size = builder_->file_size();
    f.smallest_key = builder_->smallest_key();
    f.largest_key = builder_->largest_key();
    builder_.reset();
    return s;
  }

  const CompactionOptions& options_;
  const int level_;
  VersionSet* const versions_;
  std::unique_ptr<SSTableBuilder> builder_;  // For files_.back().
  Version::Files files_;
  bool released_ = false;
};

// Whether a level below the output may hold an older version of the key.
bool MayExistBelow(const Compaction& c, std::string_view user_key) {
  for (int level = c.output_level() + 1; level < kNumLevels; ++level) {
    if (c.version->AnyFileCovers(level, user_key)) {
      return true;
    }
  }
  return false;
}

// Keeps input tables open for the length of the merge.
struct Inputs {
  std::vector<std::unique_ptr<SSTableReader>> tables;
  std::unique_ptr<Iterator> merged;
};

Status OpenInputs(const Compaction& c, const std::string& dir,
                  Inputs* inputs) {
  std::vector<std::unique_ptr<Iterator>> children;
  for (const Version::Files* files : {&c.inputs, &c.next_inputs}) {
    for (const FileMetaData& f : *files) {
      std::unique_ptr<SSTableReader> table;
      Status s = SSTableReader::Open(SSTableFileName(dir, f.file_number),
                                     &table);
      if (!s.ok()) {
        return s;
      }
      children.push_back(table->NewIterator());
      inputs->tables.push_back(std::move(table));
    }
  }
  inputs->merged = NewMergingIterator(std::move(children));
  return Status::OK();
}

Status Merge(const Compaction& c, SequenceNumber min_snapshot_seq,
             Iterator* input, OutputWriter* output, CompactionStats* stats) {
  std::string user_key;
  bool has_user_key = false;
  // A newer version of user_key is visible to every snapshot.
  bool shadowed = false;
  for (input->SeekToFirst(); input->Valid(); input->Next()) {
    ++stats->entries_read;
    ParsedInternalKey key;
    if (!ParseInternalKey(input->key(), &key)) {
      return Status::Corruption("malformed internal key in compaction input");
    }
    if (!has_user_key || key.user_key != user_key) {
      user_key.assign(key.user_key);
      has_user_key = true;
      shadowed = false;
    }
    const bool visible_to_all = key.sequence <= min_snapshot_seq;
    const bool drop =
        shadowed || (visible_to_all && key.type == kTypeDeletion &&
                     !MayExistBelow(c, key.user_key));
    shadowed = shadowed || visible_to_all;
    if (drop) {
      continue;
    }
    Status s = output->Add(input->key(), input->value());
    if (!s.ok()) {
      return s;
    }
    ++stats->entries_written;
  }
  return input->status();
}

}  // namespace

std::uint64_t MaxBytesForLevel(const CompactionOptions& options,
                               int level) noexcept {
  std::uint64_t result = options.l1_max_bytes;
  for (int i = 1; i < level; ++i) {
    result *= options.level_multiplier;
  }
  return result;
}

std::optional<Compaction> CompactionPicker::Pick(
    std::shared_ptr<const Version> version) {
  int best_level = -1;
  double best_score = 0;
  const Version::Files& l0 = version->files(0);
  if (!l0.empty() && l0.size() >= options_.l0_file_trigger) {
    best_level = 0;
    best_score = static_cast<double>(l0.size()) /
                 static_cast<double>(options_.l0_file_trigger);
  }
  for (int level = 1; level < kNumLevels - 1; ++level) {
    const std::uint64_t bytes = version->LevelBytes(level);
    const std::uint64_t limit = MaxBytesForLevel(options_, level);
    const double score =
        static_cast<double>(bytes) / static_cast<double>(limit);
    if (bytes > limit && score > best_score) {
      best_level = level;
      best_score = score;
    }
  }
  if (best_level < 0) {
    return std::nullopt;
  }

  Compaction c;
  c.level = best_level;
  std::string lo;
  std::string hi;
  if (best_level == 0) {
    // Start from the oldest file and grow the range until it is closed under
    // overlap. A file left behind can then hold no version of any key moved.
    lo = l0.back().smallest_user_key();
    hi = l0.back().largest_user_key();
    while (true) {
      Version::Files files = version->Overlapping(0, lo, hi);
      if (files.size() == c.inputs.size()) {
        break;
      }
      for (const FileMetaData& f : files) {
        lo = std::min(lo, std::string(f.smallest_user_key()));
        hi = std::max(hi, std::string(f.largest_user_key()));
      }
      c.inputs = std::move(files);
    }
  } else {
    std::string& cursor = cursor_[static_cast<std::size_t>(best_level)];
    const Version::Files& files = version->files(best_level);
    auto it = std::find_if(files.begin(), files.end(), [&](const auto& f) {
      return f.smallest_user_key() > cursor;
    });
    if (it == files.end()) {
      it = files.begin();
    }
    c.inputs = {*it};
    lo = it->smallest_user_key();
    hi = it->largest_user_key();
    cursor = hi;
  }
  c.next_inputs = version->Overlapping(best_level + 1, lo, hi);
  c.version = std::move(version);
  return c;
}

Status RunCompaction(
    const Compaction& compaction, SequenceNumber min_snapshot_seq,
    const CompactionOptions& options, VersionSet* versions,
    CompactionStats* stats,
    const std::function<void(const FileMetaData&)>& remove_input) {
  assert(compaction.output_level() < kNumLevels);
  CompactionStats local;
  VersionEdit edit;
  for (const Version::Files* files :
       {&compaction.inputs, &compaction.next_inputs}) {
    for (const FileMetaData& f : *files) {
      edit.deleted_files.emplace_back(f.level, f.file_number);
      local.bytes_read += f.file_size;
    }
  }

  OutputWriter output(options, compaction.output_level(), versions);
  {
    Inputs inputs;
    Status s = OpenInputs(compaction, versions->dir(), &inputs);
    if (s.ok()) {
      s = Merge(compaction, min_snapshot_seq, inputs.merged.get(), &output,
                &local);
    }
    if (s.ok()) {
      s = output.Finish();
    }
    if (!s.ok()) {
      return s;
    }
  }

  // From here on the outputs may be live, whatever LogAndApply returns.
  output.Release();
  edit.added_files = output.files();
  Status s = versions->LogAndApply(edit);
  if (!s.ok()) {
    return s;
  }
  for (const FileMetaData& f : output.files()) {
    local.bytes_written += f.file_size;
  }
  local.output_files = output.files().size();
  for (const Version::Files* files :
       {&compaction.inputs, &compaction.next_inputs}) {
    for (const FileMetaData& f : *files) {
      if (remove_input) {
        remove_input(f);
      } else {
        // Best effort: recovery removes unlisted tables.
        static_cast<void>(RemoveFileIfExists(
            SSTableFileName(versions->dir(), f.file_number)));
      }
    }
  }
  if (stats != nullptr) {
    *stats = local;
  }
  return Status::OK();
}

}  // namespace lsm
