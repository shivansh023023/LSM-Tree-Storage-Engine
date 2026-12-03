#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Integer and slice encodings shared by the on-disk formats.
//
// Put* appends to `dst`. Get* consumes from the front of `input` and returns
// true, or returns false and leaves `input` and the output unchanged.

namespace lsm {

inline constexpr int kMaxVarint32Bytes = 5;
inline constexpr int kMaxVarint64Bytes = 10;

void PutFixed32(std::string* dst, std::uint32_t value);
void PutFixed64(std::string* dst, std::uint64_t value);

// Require at least 4 and 8 readable bytes at `src`. Alignment is not required.
[[nodiscard]] std::uint32_t DecodeFixed32(const char* src) noexcept;
[[nodiscard]] std::uint64_t DecodeFixed64(const char* src) noexcept;

// Varints are base-128, least significant group first.
void PutVarint32(std::string* dst, std::uint32_t value);
void PutVarint64(std::string* dst, std::uint64_t value);

// Fail on truncated input and on values that do not fit the target type.
// Zero-padded (non-minimal) encodings within the maximum length are accepted.
[[nodiscard]] bool GetVarint32(std::string_view* input,
                               std::uint32_t* value) noexcept;
[[nodiscard]] bool GetVarint64(std::string_view* input,
                               std::uint64_t* value) noexcept;

// varint32 length followed by the bytes. Requires slice.size() <= UINT32_MAX.
void PutLengthPrefixedSlice(std::string* dst, std::string_view slice);

// `result` points into the buffer behind `input` and shares its lifetime.
[[nodiscard]] bool GetLengthPrefixedSlice(std::string_view* input,
                                          std::string_view* result) noexcept;

}  // namespace lsm
