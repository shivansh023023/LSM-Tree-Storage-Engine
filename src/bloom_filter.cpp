#include "lsm/bloom_filter.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace lsm {
namespace {

constexpr std::size_t kMinBits = 64;
constexpr unsigned kMaxProbes = 30;

unsigned NumProbes(std::size_t bits_per_key) noexcept {
  const long probes =
      std::lround(static_cast<double>(bits_per_key) * std::numbers::ln2);
  return static_cast<unsigned>(std::clamp<long>(probes, 1, kMaxProbes));
}

// Calls `visit(byte_index, mask)` for each probed bit until it returns false.
// Returns whether every call returned true. Requires nbits > 0.
template <typename Visit>
bool ForEachProbe(std::uint64_t hash, unsigned probes, std::uint64_t nbits,
                  Visit visit) {
  const std::uint64_t h1 = hash & 0xFFFFFFFFU;
  const std::uint64_t h2 = (hash >> 32) | 1;
  for (unsigned i = 0; i < probes; ++i) {
    const std::uint64_t bit = (h1 + i * h2) % nbits;
    if (!visit(static_cast<std::size_t>(bit / 8),
               static_cast<unsigned char>(1U << (bit % 8)))) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::uint64_t Hash64(std::string_view data) noexcept {
  std::uint64_t h = 0xCBF29CE484222325ULL;
  for (const char c : data) {
    h ^= static_cast<unsigned char>(c);
    h *= 0x100000001B3ULL;
  }
  h ^= h >> 33;
  h *= 0xFF51AFD7ED558CCDULL;
  h ^= h >> 33;
  h *= 0xC4CEB9FE1A85EC53ULL;
  h ^= h >> 33;
  return h;
}

BloomFilterBuilder::BloomFilterBuilder(std::size_t bits_per_key) noexcept
    : bits_per_key_(
          std::clamp<std::size_t>(bits_per_key, 1, kMaxBitsPerKey)) {}

void BloomFilterBuilder::AddKey(std::string_view user_key) {
  hashes_.push_back(Hash64(user_key));
}

std::string BloomFilterBuilder::Finish() {
  std::sort(hashes_.begin(), hashes_.end());
  hashes_.erase(std::unique(hashes_.begin(), hashes_.end()), hashes_.end());

  const std::size_t bits = std::max(kMinBits, hashes_.size() * bits_per_key_);
  const std::size_t bytes = (bits + 7) / 8;
  const unsigned probes = NumProbes(bits_per_key_);

  std::string filter(bytes + 1, '\0');
  filter.back() = static_cast<char>(probes);
  for (const std::uint64_t hash : hashes_) {
    ForEachProbe(hash, probes, std::uint64_t{bytes} * 8,
                 [&](std::size_t byte, unsigned char mask) {
                   filter[byte] = static_cast<char>(
                       static_cast<unsigned char>(filter[byte]) | mask);
                   return true;
                 });
  }
  hashes_.clear();
  return filter;
}

std::string MatchAllBloomFilter() {
  std::string filter(kMinBits / 8, '\xFF');
  filter.push_back(1);
  return filter;
}

bool IsValidBloomFilter(std::string_view filter) noexcept {
  if (filter.size() < kMinBits / 8 + 1) {
    return false;
  }
  const auto probes = static_cast<unsigned char>(filter.back());
  return probes >= 1 && probes <= kMaxProbes;
}

bool BloomFilterMayContain(std::string_view filter,
                           std::string_view user_key) noexcept {
  if (!IsValidBloomFilter(filter)) {
    return true;
  }
  const std::uint64_t nbits = std::uint64_t{filter.size() - 1} * 8;
  const auto probes = static_cast<unsigned char>(filter.back());
  return ForEachProbe(Hash64(user_key), probes, nbits,
                      [&](std::size_t byte, unsigned char mask) {
                        return (static_cast<unsigned char>(filter[byte]) &
                                mask) != 0;
                      });
}

}  // namespace lsm
