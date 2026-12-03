#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Bloom filter over user keys. Serialized as [bit array | num_probes (1B)].

namespace lsm {

// 64-bit FNV-1a followed by the MurmurHash3 finalizer. Part of the on-disk
// format: results must never change.
[[nodiscard]] std::uint64_t Hash64(std::string_view data) noexcept;

inline constexpr std::size_t kDefaultBloomBitsPerKey = 10;

class BloomFilterBuilder {
 public:
  // Clamped to [1, kMaxBitsPerKey]. Above about 43, the cap on probes leaves
  // little to gain.
  static constexpr std::size_t kMaxBitsPerKey = 64;

  explicit BloomFilterBuilder(
      std::size_t bits_per_key = kDefaultBloomBitsPerKey) noexcept;

  // Repeated keys count once.
  void AddKey(std::string_view user_key);

  // Returns the serialized filter and resets the builder. The result depends
  // only on the set of keys, not on their order. With no keys, it matches
  // nothing.
  [[nodiscard]] std::string Finish();

 private:
  std::size_t bits_per_key_;
  std::vector<std::uint64_t> hashes_;
};

// A valid filter that rules nothing out, for tables without Bloom filtering.
[[nodiscard]] std::string MatchAllBloomFilter();

// Whether `filter` has the form that BloomFilterBuilder produces.
[[nodiscard]] bool IsValidBloomFilter(std::string_view filter) noexcept;

// False only if the key was definitely not added. A malformed filter gives
// true: it proves nothing, and skipping a table on it could lose data.
[[nodiscard]] bool BloomFilterMayContain(std::string_view filter,
                                         std::string_view user_key) noexcept;

}  // namespace lsm
