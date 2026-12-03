#include "lsm/coding.h"

#include <cassert>
#include <concepts>
#include <cstddef>
#include <limits>

namespace lsm {
namespace {

// Shifts rather than memcpy keep the format independent of host endianness.
// Compilers reduce both loops to a single load or store where possible.
template <std::unsigned_integral T>
void PutFixed(std::string* dst, T value) {
  char buf[sizeof(T)];
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    buf[i] = static_cast<char>((value >> (8 * i)) & 0xFF);
  }
  dst->append(buf, sizeof(buf));
}

template <std::unsigned_integral T>
T DecodeFixed(const char* src) noexcept {
  T value = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    value |= static_cast<T>(static_cast<unsigned char>(src[i])) << (8 * i);
  }
  return value;
}

template <std::unsigned_integral T>
void PutVarint(std::string* dst, T value) {
  while (value >= 0x80) {
    dst->push_back(static_cast<char>((value & 0x7F) | 0x80));
    value >>= 7;
  }
  dst->push_back(static_cast<char>(value));
}

template <std::unsigned_integral T>
bool GetVarint(std::string_view* input, T* value) noexcept {
  constexpr unsigned kBits = std::numeric_limits<T>::digits;
  T result = 0;
  std::size_t pos = 0;
  for (unsigned shift = 0; shift < kBits; shift += 7) {
    if (pos == input->size()) {
      return false;  // Truncated.
    }
    const auto byte = static_cast<unsigned char>((*input)[pos++]);
    const T group = byte & 0x7F;
    if (group > (std::numeric_limits<T>::max() >> shift)) {
      return false;  // Bits beyond the width of T.
    }
    result |= group << shift;
    if ((byte & 0x80) == 0) {
      *value = result;
      input->remove_prefix(pos);
      return true;
    }
  }
  return false;  // Continuation bit set on the last permitted byte.
}

}  // namespace

void PutFixed32(std::string* dst, std::uint32_t value) { PutFixed(dst, value); }
void PutFixed64(std::string* dst, std::uint64_t value) { PutFixed(dst, value); }

std::uint32_t DecodeFixed32(const char* src) noexcept {
  return DecodeFixed<std::uint32_t>(src);
}
std::uint64_t DecodeFixed64(const char* src) noexcept {
  return DecodeFixed<std::uint64_t>(src);
}

void PutVarint32(std::string* dst, std::uint32_t value) {
  PutVarint(dst, value);
}
void PutVarint64(std::string* dst, std::uint64_t value) {
  PutVarint(dst, value);
}

bool GetVarint32(std::string_view* input, std::uint32_t* value) noexcept {
  return GetVarint(input, value);
}
bool GetVarint64(std::string_view* input, std::uint64_t* value) noexcept {
  return GetVarint(input, value);
}

void PutLengthPrefixedSlice(std::string* dst, std::string_view slice) {
  assert(slice.size() <= std::numeric_limits<std::uint32_t>::max());
  PutVarint32(dst, static_cast<std::uint32_t>(slice.size()));
  dst->append(slice);
}

bool GetLengthPrefixedSlice(std::string_view* input,
                            std::string_view* result) noexcept {
  std::string_view rest = *input;
  std::uint32_t length = 0;
  if (!GetVarint32(&rest, &length) || length > rest.size()) {
    return false;
  }
  *result = rest.substr(0, length);
  rest.remove_prefix(length);
  *input = rest;
  return true;
}

}  // namespace lsm
