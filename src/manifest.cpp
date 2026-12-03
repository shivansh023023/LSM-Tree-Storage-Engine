#include "lsm/manifest.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

#include "lsm/coding.h"
#include "lsm/file_util.h"
#include "lsm/filename.h"

namespace lsm {
namespace {

constexpr std::uint8_t kVersionEditRecord = 0x01;

enum FieldTag : std::uint32_t {
  kLogNumber = 1,
  kNextFileNumber = 2,
  kLastSequence = 3,
  kDeletedFile = 4,
  kNewFile = 5,
};

// Leaves room to allocate numbers without wrapping.
constexpr std::uint64_t kMaxFileNumber = ~std::uint64_t{0} >> 1;

void PutField(std::string* dst, FieldTag tag, std::uint64_t value) {
  PutVarint32(dst, tag);
  PutVarint64(dst, value);
}

bool GetOnce(std::string_view* input, std::optional<std::uint64_t>* field) {
  std::uint64_t value = 0;
  if (field->has_value() || !GetVarint64(input, &value)) {
    return false;
  }
  *field = value;
  return true;
}

bool GetLevel(std::string_view* input, int* level) {
  std::uint32_t value = 0;
  if (!GetVarint32(input, &value) || value >= kNumLevels) {
    return false;
  }
  *level = static_cast<int>(value);
  return true;
}

bool GetInternalKey(std::string_view* input, std::string* key) {
  std::string_view slice;
  ParsedInternalKey ignored;
  if (!GetLengthPrefixedSlice(input, &slice) ||
      !ParseInternalKey(slice, &ignored)) {
    return false;
  }
  key->assign(slice);
  return true;
}

// Reads the edit at the front of `input`.
bool ReadEdit(std::string_view input, VersionEdit* edit, std::size_t* size) {
  LogRecordView record;
  if (!ParseLogRecord(input, &record) || record.type != kVersionEditRecord ||
      !VerifyLogRecord(record) || !VersionEdit::Decode(record.payload, edit)) {
    return false;
  }
  *size = record.EncodedSize();
  return true;
}

Status FilesystemError(const char* op, const std::string& path,
                       const std::error_code& error) {
  return Status::IOError(std::string(op) + " " + path + ": " +
                         error.message());
}

Status FileExists(const std::string& path, bool* exists) {
  std::error_code error;
  *exists = std::filesystem::exists(path, error);
  return error ? FilesystemError("stat", path, error) : Status::OK();
}

Status SetCurrent(const std::string& dir, std::uint64_t manifest_number) {
  const std::string path = CurrentFileName(dir);
  const std::string temp = TempFileName(path);
  const std::string manifest = ManifestFileName(dir, manifest_number);
  Status s = RemoveFileIfExists(temp);  // Left by a crash.
  AppendFile file;
  if (s.ok()) {
    s = file.Create(temp);
  }
  if (s.ok()) {
    s = file.Append(manifest.substr(dir.size() + 1) + "\n");
  }
  if (s.ok()) {
    s = file.Sync();
  }
  if (s.ok()) {
    s = file.Close();
  }
  if (s.ok()) {
    s = RenameFile(temp, path);
  }
  if (s.ok()) {
    s = SyncDirectory(dir);
  }
  return s;
}

}  // namespace

// ---- VersionEdit ----

std::string VersionEdit::Encode() const {
  std::string dst;
  if (log_number) {
    PutField(&dst, kLogNumber, *log_number);
  }
  if (next_file_number) {
    PutField(&dst, kNextFileNumber, *next_file_number);
  }
  if (last_sequence) {
    PutField(&dst, kLastSequence, *last_sequence);
  }
  for (const auto& [level, number] : deleted_files) {
    PutVarint32(&dst, kDeletedFile);
    PutVarint32(&dst, static_cast<std::uint32_t>(level));
    PutVarint64(&dst, number);
  }
  for (const FileMetaData& f : added_files) {
    PutVarint32(&dst, kNewFile);
    PutVarint32(&dst, static_cast<std::uint32_t>(f.level));
    PutVarint64(&dst, f.file_number);
    PutVarint64(&dst, f.file_size);
    PutLengthPrefixedSlice(&dst, f.smallest_key);
    PutLengthPrefixedSlice(&dst, f.largest_key);
  }
  return dst;
}

bool VersionEdit::Decode(std::string_view input, VersionEdit* edit) {
  VersionEdit result;
  while (!input.empty()) {
    std::uint32_t tag = 0;
    if (!GetVarint32(&input, &tag)) {
      return false;
    }
    bool ok = false;
    switch (tag) {
      case kLogNumber:
        ok = GetOnce(&input, &result.log_number);
        break;
      case kNextFileNumber:
        ok = GetOnce(&input, &result.next_file_number);
        break;
      case kLastSequence:
        ok = GetOnce(&input, &result.last_sequence);
        break;
      case kDeletedFile: {
        auto& [level, number] = result.deleted_files.emplace_back();
        ok = GetLevel(&input, &level) && GetVarint64(&input, &number);
        break;
      }
      case kNewFile: {
        FileMetaData& f = result.added_files.emplace_back();
        ok = GetLevel(&input, &f.level) &&
             GetVarint64(&input, &f.file_number) &&
             GetVarint64(&input, &f.file_size) &&
             GetInternalKey(&input, &f.smallest_key) &&
             GetInternalKey(&input, &f.largest_key);
        break;
      }
      default:
        break;
    }
    if (!ok) {
      return false;
    }
  }
  *edit = std::move(result);
  return true;
}

// ---- Version ----

std::uint64_t Version::LevelBytes(int level) const {
  std::uint64_t total = 0;
  for (const FileMetaData& f : files(level)) {
    total += f.file_size;
  }
  return total;
}

Version::Files Version::Overlapping(int level, std::string_view lo,
                                    std::string_view hi) const {
  Files result;
  for (const FileMetaData& f : files(level)) {
    if (f.Overlaps(lo, hi)) {
      result.push_back(f);
    }
  }
  return result;
}

bool Version::AnyFileCovers(int level, std::string_view user_key) const {
  const Files& all = files(level);
  return std::any_of(all.begin(), all.end(), [&](const FileMetaData& f) {
    return f.Overlaps(user_key, user_key);
  });
}

Status Version::Apply(const VersionEdit& edit, Version* result) const {
  Version next = *this;
  for (const auto& [level, number] : edit.deleted_files) {
    if (level < 0 || level >= kNumLevels) {
      return Status::InvalidArgument("level out of range");
    }
    Files& files = next.levels_[static_cast<std::size_t>(level)];
    const auto it =
        std::find_if(files.begin(), files.end(), [n = number](const auto& f) {
          return f.file_number == n;
        });
    if (it == files.end()) {
      return Status::InvalidArgument("deleted file is not live: " +
                                     std::to_string(number));
    }
    files.erase(it);
  }
  for (const FileMetaData& f : edit.added_files) {
    ParsedInternalKey ignored;
    if (f.level < 0 || f.level >= kNumLevels) {
      return Status::InvalidArgument("level out of range");
    }
    if (!ParseInternalKey(f.smallest_key, &ignored) ||
        !ParseInternalKey(f.largest_key, &ignored) ||
        InternalKeyComparator().Compare(f.smallest_key, f.largest_key) > 0) {
      return Status::InvalidArgument("bad key range of file " +
                                     std::to_string(f.file_number));
    }
    next.levels_[static_cast<std::size_t>(f.level)].push_back(f);
  }

  std::vector<std::uint64_t> numbers;
  for (std::size_t level = 0; level < next.levels_.size(); ++level) {
    Files& files = next.levels_[level];
    if (level == 0) {
      std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.file_number > b.file_number;
      });
    } else {
      std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return InternalKeyComparator().Compare(a.smallest_key,
                                               b.smallest_key) < 0;
      });
      for (std::size_t i = 1; i < files.size(); ++i) {
        if (files[i - 1].largest_user_key() >= files[i].smallest_user_key()) {
          return Status::InvalidArgument("files overlap in level " +
                                         std::to_string(level));
        }
      }
    }
    for (const FileMetaData& f : files) {
      numbers.push_back(f.file_number);
    }
  }
  std::sort(numbers.begin(), numbers.end());
  if (std::adjacent_find(numbers.begin(), numbers.end()) != numbers.end()) {
    return Status::InvalidArgument("file listed twice");
  }
  *result = std::move(next);
  return Status::OK();
}

// ---- VersionSet ----

Status VersionSet::ApplyEdit(const State& base, const VersionEdit& edit,
                             State* result) {
  State next = base;
  next.log_number = edit.log_number.value_or(base.log_number);
  next.next_file_number =
      edit.next_file_number.value_or(base.next_file_number);
  next.last_sequence = edit.last_sequence.value_or(base.last_sequence);
  if (next.log_number < base.log_number ||
      next.next_file_number < base.next_file_number ||
      next.last_sequence < base.last_sequence) {
    return Status::InvalidArgument("counter moves backwards");
  }
  if (next.next_file_number > kMaxFileNumber ||
      next.log_number >= next.next_file_number ||
      next.last_sequence > kMaxSequenceNumber) {
    return Status::InvalidArgument("counter out of range");
  }
  for (const FileMetaData& f : edit.added_files) {
    if (f.file_number == 0 || f.file_number >= next.next_file_number) {
      return Status::InvalidArgument("file number was never allocated: " +
                                     std::to_string(f.file_number));
    }
  }
  auto version = std::make_shared<Version>();
  Status s = base.version->Apply(edit, version.get());
  if (s.ok()) {
    next.version = std::move(version);
    *result = std::move(next);
  }
  return s;
}

Status VersionSet::Create(const std::string& dir,
                          std::unique_ptr<VersionSet>* result) {
  bool exists = false;
  Status s = FileExists(CurrentFileName(dir), &exists);
  if (!s.ok()) {
    return s;
  }
  if (exists) {
    return Status::InvalidArgument("database exists: " + dir);
  }
  std::error_code error;
  std::filesystem::directory_iterator it(dir, error);
  for (const std::filesystem::directory_iterator end; !error && it != end;
       it.increment(error)) {
    FileType type{};
    std::uint64_t number = 0;
    if (!ParseFileName(it->path().filename().string(), &type, &number)) {
      continue;
    }
    bool has_data = type == FileType::kSSTable;
    if (type == FileType::kWAL) {
      has_data = std::filesystem::file_size(it->path(), error) != 0;
      if (error) {
        break;
      }
    }
    if (has_data) {
      return Status::Corruption("CURRENT is missing but data exists: " +
                                it->path().string());
    }
  }
  if (error) {
    return FilesystemError("list", dir, error);
  }

  std::unique_ptr<VersionSet> versions(new VersionSet(dir));
  s = versions->SkipNumbersOnDisk();
  if (s.ok()) {
    s = versions->StartManifest();
  }
  if (s.ok()) {
    *result = std::move(versions);
  }
  return s;
}

Status VersionSet::Recover(const std::string& dir,
                           std::unique_ptr<VersionSet>* result) {
  std::unique_ptr<VersionSet> versions(new VersionSet(dir));
  Status s = versions->Load();
  if (s.ok()) {
    s = versions->CheckFiles();
  }
  if (s.ok()) {
    s = versions->SkipNumbersOnDisk();
  }
  if (s.ok()) {
    s = versions->StartManifest();
  }
  if (s.ok()) {
    *result = std::move(versions);
  }
  return s;
}

Status VersionSet::Load() {
  const std::string current = CurrentFileName(dir_);
  bool exists = false;
  Status s = FileExists(current, &exists);
  if (s.ok() && !exists) {
    s = Status::Corruption("missing " + current);
  }
  std::string contents;
  if (s.ok()) {
    s = ReadFile(current, &contents);
  }
  if (!s.ok()) {
    return s;
  }
  FileType type{};
  std::uint64_t number = 0;
  if (!contents.ends_with('\n') ||
      !ParseFileName(std::string_view(contents).substr(0, contents.size() - 1),
                     &type, &number) ||
      type != FileType::kManifest) {
    return Status::Corruption("malformed " + current);
  }
  const std::string manifest = ManifestFileName(dir_, number);
  s = FileExists(manifest, &exists);
  if (s.ok() && !exists) {
    s = Status::Corruption("CURRENT names a missing file: " + manifest);
  }
  return s.ok() ? Replay(manifest) : s;
}

Status VersionSet::Replay(const std::string& path) {
  std::string contents;
  Status s = ReadFile(path, &contents);
  if (!s.ok()) {
    return s;
  }
  const auto corruption = [&](std::size_t offset, const std::string& what) {
    return Status::Corruption(path + " at offset " + std::to_string(offset) +
                              ": " + what);
  };
  std::string_view rest = contents;
  VersionEdit edit;
  std::size_t size = 0;
  while (ReadEdit(rest, &edit, &size)) {
    const std::size_t offset = contents.size() - rest.size();
    // The first edit is a complete snapshot of the state.
    if (offset == 0 && !(edit.log_number && edit.next_file_number &&
                         edit.last_sequence && edit.deleted_files.empty())) {
      return corruption(offset, "first edit is not a snapshot");
    }
    s = ApplyEdit(state_, edit, &state_);
    if (!s.ok()) {
      return corruption(offset, s.message());
    }
    rest.remove_prefix(size);
  }
  const std::size_t valid = contents.size() - rest.size();
  if (valid == 0) {
    // Synced before CURRENT named this file, so it cannot be torn.
    return corruption(0, "no valid snapshot");
  }
  for (std::size_t i = 1; i < rest.size(); ++i) {
    if (ReadEdit(rest.substr(i), &edit, &size)) {
      return corruption(valid, "invalid edit followed by a valid one");
    }
  }
  return Status::OK();
}

Status VersionSet::CheckFiles() const {
  for (int level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& f : state_.version->files(level)) {
      const std::string path = SSTableFileName(dir_, f.file_number);
      std::error_code error;
      const std::uintmax_t size = std::filesystem::file_size(path, error);
      if (error == std::errc::no_such_file_or_directory) {
        return Status::Corruption("live table is missing: " + path);
      }
      if (error) {
        return FilesystemError("stat", path, error);
      }
      if (size != f.file_size) {
        return Status::Corruption("live table has wrong size: " + path);
      }
    }
  }
  return Status::OK();
}

Status VersionSet::SkipNumbersOnDisk() {
  std::error_code error;
  std::filesystem::directory_iterator it(dir_, error);
  for (const std::filesystem::directory_iterator end; !error && it != end;
       it.increment(error)) {
    FileType type{};
    std::uint64_t number = 0;
    std::string name = it->path().filename().string();
    // The output that a temporary file was meant for also has a number.
    if (name.ends_with(".tmp")) {
      name.resize(name.size() - 4);
    }
    if (!ParseFileName(name, &type, &number)) {
      continue;
    }
    if (number >= kMaxFileNumber) {
      return Status::Corruption("file number out of range: " +
                                it->path().string());
    }
    state_.next_file_number = std::max(state_.next_file_number, number + 1);
  }
  return error ? FilesystemError("list", dir_, error) : Status::OK();
}

Status VersionSet::StartManifest() {
  manifest_number_ = state_.next_file_number++;
  VersionEdit snapshot;
  snapshot.log_number = state_.log_number;
  snapshot.next_file_number = state_.next_file_number;
  snapshot.last_sequence = state_.last_sequence;
  for (int level = 0; level < kNumLevels; ++level) {
    const Version::Files& files = state_.version->files(level);
    snapshot.added_files.insert(snapshot.added_files.end(), files.begin(),
                                files.end());
  }
  Status s = log_.Create(ManifestFileName(dir_, manifest_number_));
  if (s.ok()) {
    s = log_.AddRecord(kVersionEditRecord, snapshot.Encode(), true);
  }
  if (s.ok()) {
    s = SetCurrent(dir_, manifest_number_);
  }
  return s;
}

Status VersionSet::LogAndApply(const VersionEdit& edit) {
  const std::lock_guard log_lock(log_mutex_);
  if (!log_.status().ok()) {
    return log_.status();
  }
  State base;
  {
    const std::lock_guard lock(mutex_);
    base = state_;
  }
  VersionEdit stamped = edit;
  if (!stamped.next_file_number) {
    stamped.next_file_number = base.next_file_number;
  }
  State next;
  Status s = ApplyEdit(base, stamped, &next);
  if (s.ok()) {
    s = log_.AddRecord(kVersionEditRecord, stamped.Encode(), true);
  }
  if (s.ok()) {
    const std::lock_guard lock(mutex_);
    // Numbers may have been allocated during the write.
    next.next_file_number =
        std::max(next.next_file_number, state_.next_file_number);
    state_ = std::move(next);
  }
  return s;
}

std::shared_ptr<const Version> VersionSet::current() const {
  const std::lock_guard lock(mutex_);
  return state_.version;
}

std::uint64_t VersionSet::NewFileNumber() {
  const std::lock_guard lock(mutex_);
  return state_.next_file_number++;
}

std::uint64_t VersionSet::next_file_number() const {
  const std::lock_guard lock(mutex_);
  return state_.next_file_number;
}

SequenceNumber VersionSet::last_sequence() const {
  const std::lock_guard lock(mutex_);
  return state_.last_sequence;
}

std::uint64_t VersionSet::log_number() const {
  const std::lock_guard lock(mutex_);
  return state_.log_number;
}

std::uint64_t VersionSet::manifest_number() const {
  const std::lock_guard lock(mutex_);
  return manifest_number_;
}

}  // namespace lsm
