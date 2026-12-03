#include "lsm/internal_key.h"

#include <cassert>

#include "lsm/coding.h"

namespace lsm {

std::uint64_t PackTag(SequenceNumber seq, ValueType type) noexcept {
  assert(seq <= kMaxSequenceNumber);
  return (seq << 8) | type;
}

void AppendInternalKey(std::string* dst, std::string_view user_key,
                       SequenceNumber seq, ValueType type) {
  dst->reserve(dst->size() + user_key.size() + kTagSize);
  dst->append(user_key);
  PutFixed64(dst, PackTag(seq, type));
}

bool ParseInternalKey(std::string_view internal_key,
                      ParsedInternalKey* result) noexcept {
  if (internal_key.size() < kTagSize) {
    return false;
  }
  const std::uint64_t tag = ExtractTag(internal_key);
  const auto type = static_cast<std::uint8_t>(tag & 0xFF);
  if (type != kTypeDeletion && type != kTypeValue) {
    return false;
  }
  result->user_key = ExtractUserKey(internal_key);
  result->sequence = tag >> 8;
  result->type = static_cast<ValueType>(type);
  return true;
}

std::string_view ExtractUserKey(std::string_view internal_key) noexcept {
  assert(internal_key.size() >= kTagSize);
  return {internal_key.data(), internal_key.size() - kTagSize};
}

std::uint64_t ExtractTag(std::string_view internal_key) noexcept {
  assert(internal_key.size() >= kTagSize);
  return DecodeFixed64(internal_key.data() + internal_key.size() - kTagSize);
}

int InternalKeyComparator::Compare(std::string_view a,
                                   std::string_view b) const noexcept {
  // char_traits<char> compares bytes as unsigned char.
  const int by_user_key = ExtractUserKey(a).compare(ExtractUserKey(b));
  if (by_user_key != 0) {
    return by_user_key;
  }
  const std::uint64_t tag_a = ExtractTag(a);
  const std::uint64_t tag_b = ExtractTag(b);
  if (tag_a == tag_b) {
    return 0;
  }
  return tag_a > tag_b ? -1 : 1;
}

}  // namespace lsm
