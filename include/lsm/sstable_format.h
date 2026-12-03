#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "lsm/status.h"

// Encoding of the parts of an SSTable:
//
//   [data block + CRC]... [filter block + CRC] [index block + CRC] [footer]
//
// Get* functions consume from the front of `input` and return true, or return
// false and leave `input` and the output unchanged.

namespace lsm {

inline constexpr std::size_t kBlockTrailerSize = 4;
inline constexpr std::size_t kFooterSize = 48;
inline constexpr std::uint32_t kSSTableFormatVersion = 1;
inline constexpr std::uint64_t kSSTableMagic = 0x4C534D5452454531ULL;

// Location of a block. `size` excludes the trailer.
struct BlockHandle {
  std::uint64_t offset = 0;
  std::uint64_t size = 0;

  friend bool operator==(const BlockHandle&, const BlockHandle&) = default;
};

void PutBlockHandle(std::string* dst, const BlockHandle& handle);
[[nodiscard]] bool GetBlockHandle(std::string_view* input,
                                  BlockHandle* handle) noexcept;

struct Footer {
  BlockHandle filter;
  BlockHandle index;

  // Exactly kFooterSize bytes.
  [[nodiscard]] std::string Encode() const;
  // Verifies size, magic, CRC and version. Does not check the handles.
  static Status Decode(std::string_view input, Footer* footer);
};

// Appends the CRC of `contents`, which may be `*dst` itself.
void AppendBlockTrailer(std::string* dst, std::string_view contents);

// Checks the CRC of a block with its trailer, and sets `contents` to the block
// without it.
Status VerifyBlock(std::string_view block_with_trailer,
                   std::string_view* contents);

// [klen varint32][vlen varint32][InternalKey][value]
struct DataEntry {
  std::string_view internal_key;
  std::string_view value;
};

void PutDataEntry(std::string* dst, std::string_view internal_key,
                  std::string_view value);
// Also fails if the key is not a well-formed InternalKey.
[[nodiscard]] bool GetDataEntry(std::string_view* input,
                                DataEntry* entry) noexcept;

// [klen varint32][last InternalKey of the block][offset varint64][size varint64]
struct IndexEntry {
  std::string_view last_key;
  BlockHandle handle;
};

void PutIndexEntry(std::string* dst, std::string_view last_key,
                   const BlockHandle& handle);
// Also fails if the key is not a well-formed InternalKey.
[[nodiscard]] bool GetIndexEntry(std::string_view* input,
                                 IndexEntry* entry) noexcept;

}  // namespace lsm
