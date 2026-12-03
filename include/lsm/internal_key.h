#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// InternalKey: [user key | tag (fixed64)], tag = (seq << 8) | type.

namespace lsm {

using SequenceNumber = std::uint64_t;

// Sequence numbers share a 64-bit tag with the 8-bit type.
inline constexpr SequenceNumber kMaxSequenceNumber =
    (SequenceNumber{1} << 56) - 1;

// Stored on disk; values must not change.
enum ValueType : std::uint8_t {
  kTypeDeletion = 0x00,
  kTypeValue = 0x01,
};

// Tags sort descending, so seeking with the highest type finds every entry at
// the target sequence number.
inline constexpr ValueType kTypeForSeek = kTypeValue;

inline constexpr std::size_t kTagSize = 8;

// Requires seq <= kMaxSequenceNumber.
[[nodiscard]] std::uint64_t PackTag(SequenceNumber seq, ValueType type) noexcept;

void AppendInternalKey(std::string* dst, std::string_view user_key,
                       SequenceNumber seq, ValueType type);

struct ParsedInternalKey {
  std::string_view user_key;  // Points into the parsed buffer.
  SequenceNumber sequence = 0;
  ValueType type = kTypeDeletion;
};

// Fails, leaving `result` unchanged, if the key is too short for a tag or the
// type is unknown.
[[nodiscard]] bool ParseInternalKey(std::string_view internal_key,
                                    ParsedInternalKey* result) noexcept;

// Both require internal_key.size() >= kTagSize.
[[nodiscard]] std::string_view ExtractUserKey(
    std::string_view internal_key) noexcept;
[[nodiscard]] std::uint64_t ExtractTag(std::string_view internal_key) noexcept;

// An owned, encoded internal key.
class InternalKey {
 public:
  InternalKey(std::string_view user_key, SequenceNumber seq, ValueType type) {
    AppendInternalKey(&rep_, user_key, seq, type);
  }

  [[nodiscard]] std::string_view Encode() const noexcept { return rep_; }
  [[nodiscard]] std::string_view user_key() const noexcept {
    return ExtractUserKey(rep_);
  }

 private:
  std::string rep_;
};

// Seek target for the newest version of a key visible at a snapshot.
class LookupKey {
 public:
  LookupKey(std::string_view user_key, SequenceNumber snapshot_seq)
      : key_(user_key, snapshot_seq, kTypeForSeek) {}

  [[nodiscard]] std::string_view internal_key() const noexcept {
    return key_.Encode();
  }
  [[nodiscard]] std::string_view user_key() const noexcept {
    return key_.user_key();
  }

 private:
  InternalKey key_;
};

// User key ascending (unsigned bytewise), then tag descending (newest first).
class InternalKeyComparator {
 public:
  // Negative, zero or positive. Both keys must be at least kTagSize bytes.
  [[nodiscard]] int Compare(std::string_view a,
                            std::string_view b) const noexcept;

  [[nodiscard]] bool operator()(std::string_view a,
                                std::string_view b) const noexcept {
    return Compare(a, b) < 0;
  }
};

}  // namespace lsm
