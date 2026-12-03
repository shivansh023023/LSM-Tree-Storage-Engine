#include "lsm/sstable_format.h"

#include <cassert>
#include <limits>

#include "lsm/coding.h"
#include "lsm/crc32c.h"
#include "lsm/internal_key.h"

namespace lsm {
namespace {

constexpr std::size_t kFooterVersionOffset = 32;
constexpr std::size_t kFooterCrcOffset = 36;
constexpr std::size_t kFooterMagicOffset = 40;

std::uint32_t MaskedCrc(std::string_view data) noexcept {
  return crc32c::Mask(crc32c::Value(data.data(), data.size()));
}

bool IsInternalKey(std::string_view key) noexcept {
  ParsedInternalKey ignored;
  return ParseInternalKey(key, &ignored);
}

}  // namespace

void PutBlockHandle(std::string* dst, const BlockHandle& handle) {
  PutVarint64(dst, handle.offset);
  PutVarint64(dst, handle.size);
}

bool GetBlockHandle(std::string_view* input, BlockHandle* handle) noexcept {
  std::string_view rest = *input;
  BlockHandle result;
  if (!GetVarint64(&rest, &result.offset) ||
      !GetVarint64(&rest, &result.size)) {
    return false;
  }
  *input = rest;
  *handle = result;
  return true;
}

std::string Footer::Encode() const {
  std::string dst;
  dst.reserve(kFooterSize);
  PutFixed64(&dst, filter.offset);
  PutFixed64(&dst, filter.size);
  PutFixed64(&dst, index.offset);
  PutFixed64(&dst, index.size);
  PutFixed32(&dst, kSSTableFormatVersion);
  PutFixed32(&dst, MaskedCrc(dst));
  PutFixed64(&dst, kSSTableMagic);
  return dst;
}

Status Footer::Decode(std::string_view input, Footer* footer) {
  if (input.size() != kFooterSize) {
    return Status::Corruption("SSTable footer has wrong size");
  }
  const char* const p = input.data();
  if (DecodeFixed64(p + kFooterMagicOffset) != kSSTableMagic) {
    return Status::Corruption("bad SSTable magic");
  }
  if (DecodeFixed32(p + kFooterCrcOffset) !=
      MaskedCrc(input.substr(0, kFooterCrcOffset))) {
    return Status::Corruption("SSTable footer checksum mismatch");
  }
  if (DecodeFixed32(p + kFooterVersionOffset) != kSSTableFormatVersion) {
    return Status::Corruption("unknown SSTable format version");
  }
  footer->filter = {DecodeFixed64(p), DecodeFixed64(p + 8)};
  footer->index = {DecodeFixed64(p + 16), DecodeFixed64(p + 24)};
  return Status::OK();
}

void AppendBlockTrailer(std::string* dst, std::string_view contents) {
  PutFixed32(dst, MaskedCrc(contents));
}

Status VerifyBlock(std::string_view block_with_trailer,
                   std::string_view* contents) {
  if (block_with_trailer.size() < kBlockTrailerSize) {
    return Status::Corruption("SSTable block too short");
  }
  const std::size_t size = block_with_trailer.size() - kBlockTrailerSize;
  const std::string_view data = block_with_trailer.substr(0, size);
  if (DecodeFixed32(block_with_trailer.data() + size) != MaskedCrc(data)) {
    return Status::Corruption("SSTable block checksum mismatch");
  }
  *contents = data;
  return Status::OK();
}

void PutDataEntry(std::string* dst, std::string_view internal_key,
                  std::string_view value) {
  assert(internal_key.size() <= std::numeric_limits<std::uint32_t>::max());
  assert(value.size() <= std::numeric_limits<std::uint32_t>::max());
  PutVarint32(dst, static_cast<std::uint32_t>(internal_key.size()));
  PutVarint32(dst, static_cast<std::uint32_t>(value.size()));
  dst->append(internal_key);
  dst->append(value);
}

bool GetDataEntry(std::string_view* input, DataEntry* entry) noexcept {
  std::string_view rest = *input;
  std::uint32_t key_size = 0;
  std::uint32_t value_size = 0;
  if (!GetVarint32(&rest, &key_size) || !GetVarint32(&rest, &value_size) ||
      key_size > rest.size() || value_size > rest.size() - key_size) {
    return false;
  }
  const std::string_view key = rest.substr(0, key_size);
  if (!IsInternalKey(key)) {
    return false;
  }
  entry->internal_key = key;
  entry->value = rest.substr(key_size, value_size);
  rest.remove_prefix(key_size);
  rest.remove_prefix(value_size);
  *input = rest;
  return true;
}

void PutIndexEntry(std::string* dst, std::string_view last_key,
                   const BlockHandle& handle) {
  PutLengthPrefixedSlice(dst, last_key);
  PutBlockHandle(dst, handle);
}

bool GetIndexEntry(std::string_view* input, IndexEntry* entry) noexcept {
  std::string_view rest = *input;
  IndexEntry result;
  if (!GetLengthPrefixedSlice(&rest, &result.last_key) ||
      !GetBlockHandle(&rest, &result.handle) ||
      !IsInternalKey(result.last_key)) {
    return false;
  }
  *input = rest;
  *entry = result;
  return true;
}

}  // namespace lsm
