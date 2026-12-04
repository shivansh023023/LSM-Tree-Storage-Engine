# LSM-Tree Storage Engine

[![CI](https://github.com/shivansh023023/LSM-Tree-Storage-Engine/actions/workflows/ci.yml/badge.svg)](https://github.com/shivansh023023/LSM-Tree-Storage-Engine/actions/workflows/ci.yml)

A crash-safe, embedded key-value store in C++20, built from scratch with the
architecture of LevelDB and RocksDB. The library has no dependencies beyond the
standard library and POSIX.

## Features

- **Crash safety.** Writes go to a checksummed write-ahead log first. Flushes and
  compactions commit through a `MANIFEST` log in one atomic step. Recovery drops
  a torn tail, and reports damage elsewhere instead of skipping it.
- **Corruption detection.** Every log record, table block and footer carries a
  CRC32C. A damaged block is an error, never a missing key.
- **Concurrent reads.** Reads take a brief lock to pin a consistent view, then
  search the SkipList MemTables and immutable tables without locks, alongside
  writes, flushes and compactions.
- **Leveled compaction.** A background thread merges overlapping tables, drops
  old versions, and drops tombstones once nothing older can reappear.
- **Bloom filters.** About 1% false positives at 10 bits per key.
- **Snapshots and scans.** Ordered iteration and point reads at a fixed point in
  the write history.

## Architecture

```
            Put / Delete                              Get / Scan
                 |                                        |
                 v                                        v
   +------------------------+                 +------------------------+
   | WAL (append, fsync)    |                 | Active MemTable        |
   +------------------------+                 +------------------------+
                 |                                        |
                 v                                        v
   +------------------------+    full         +------------------------+
   | Active MemTable        | --------------> | Immutable MemTable     |
   | (concurrent SkipList)  |                 +------------------------+
   +------------------------+                   |         |
                                     flush      |         v
                 +------------------------------+   L0, newest first
                 v                                        |
   +------------------------+                             v
   | L0   overlapping       |                  L1 ... L6, one table each
   +------------------------+
                 |  compaction                 In each table:
                 v                             Bloom filter
   +------------------------+                    -> sparse index
   | L1 ... L6  sorted,     |                      -> one 4 KiB block
   | non-overlapping        |
   +------------------------+    MANIFEST: which tables are live, at what level
```

File formats, recovery rules and compaction are specified in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Quickstart

Needs Linux, CMake 3.25+, Ninja, and GCC 13 or Clang 18 (the versions tested). The
tests download GoogleTest.

```bash
cmake -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
ctest --test-dir build-release --output-on-failure -j 4
```

Add `-DBUILD_TESTING=OFF` to skip the tests.

### Command line

```
$ ./build-release/lsm_cli /tmp/demo
Type help for commands.
lsm> put user:1 Ada Lovelace
OK
lsm> put user:2 Alan Turing
OK
lsm> del user:1
OK
lsm> get user:1
(not found)
lsm> scan
user:2 => Alan Turing
(1 entry)
lsm> quit
```

Commands can also be piped in.

### Embedding

`CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.25)
project(app LANGUAGES CXX)

include(FetchContent)
FetchContent_Declare(
  lsm
  GIT_REPOSITORY https://github.com/shivansh023023/LSM-Tree-Storage-Engine.git
  GIT_TAG main  # Better: a commit hash.
)
FetchContent_MakeAvailable(lsm)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE lsm::core)
```

This builds only the library, without tests, tools or `-Werror`.

`main.cpp`:

```cpp
#include <iostream>
#include <memory>
#include <string>

#include "lsm/db.h"

int main() {
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open("/tmp/my_db", lsm::Options{}, &db);
  if (s.ok()) s = db->Put("hello", "world");  // Durable: sync is the default.
  if (s.ok()) s = db->Put("bulk", "data", {.sync = false});

  std::string value;
  if (s.ok()) s = db->Get("hello", &value);
  if (!s.ok()) {
    std::cerr << s.ToString() << '\n';
    return 1;
  }
  std::cout << value << '\n';

  const auto it = db->NewScanIterator();
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    std::cout << it->key() << " => " << it->value() << '\n';
  }
  return it->status().ok() ? 0 : 1;  // Always check after a scan.
}
```

## Benchmarks

Reproduce with `./build-release/lsm_bench` (about 30 seconds). Pass `--dir=<path>`
if your temporary directory is in memory, where syncing costs nothing.

Setup: AMD Ryzen 7 7840HS laptop (`powersave` governor), Samsung
MZVL41T0HBLB NVMe drive with ext4, Pop!_OS 24.04 with Linux 7.2.6, GCC 13.3 with `-O3 -DNDEBUG`. One
client thread, 16-byte keys, 100-byte values. The tables are the first of three
runs. All data fits in the page cache, so reads measure CPU cost, not the drive.

### Writes: the cost of `fsync`

| Workload | Puts | Ops/sec | p50 (µs) | p99 (µs) | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sequential, sync=false | 200,000 | 566,598 | 1.28 | 4.16 | 3.27 |
| Random, sync=false | 200,000 | 450,003 | 1.53 | 4.53 | 4.31 |
| Sequential, sync=true | 3,000 | 595 | 1288.34 | 3043.72 | 2.32 |
| Random, sync=true | 3,000 | 679 | 1127.65 | 2862.49 | 2.32 |

A synced write is about 660 to 950 times slower than an unsynced one, as every
write waits for its own `fsync` (there is no group commit). Unsynced writes survive
a process crash, but the latest may be lost on power failure. Synced throughput
was the noisiest result, at 595 to 935 ops/sec across the three runs.

Write amplification is (WAL + table bytes) / user bytes, after a final flush. The
3,000-write runs only ever flush once, so compaction is not in their figure.

### Missing keys: Bloom filters

300,000 stored keys; lookups of absent keys that fall between them.

| Bloom filter | Gets | Ops/sec | p50 (µs) | p99 (µs) | Skips | Skip rate | Block reads | Levels |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on (10 bits/key) | 100,000 | 1,740,260 | 0.25 | 9.55 | 355,245 | 99.20% | 2,848 | L0:2 L1:4 L2:32 |
| off | 100,000 | 31,075 | 34.98 | 39.95 | 0 | 0.00% | 358,093 | L0:2 L1:4 L2:32 |

The filters answer 99.2% of table lookups, avoid 99.2% of block reads and make
missing-key reads **56 times faster**. The p99 of about 10 µs is the cost of the
false positives, which still read a block.

### Point hits and mixed workload

300,000 stored keys, chosen uniformly; mixed is 80% Get and 20% Put.

| Workload | Ops | Ops/sec | p50 (µs) | p99 (µs) | Block reads | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Get hits | 100,000 | 102,482 | 9.44 | 18.55 | 101,967 | - |
| Mixed, all | 500,000 | 114,625 | - | - | 403,182 | 9.42 |
| Mixed, Get | 399,955 | - | 9.78 | 19.09 | - | - |
| Mixed, Put | 100,045 | - | 1.64 | 5.64 | - | - |

A hit reads about one block. Of its 9.4 µs, roughly 7.5 µs is the table-driven
software CRC32C over 4 KiB (measured on its own). Hardware CRC instructions and a
block cache are the obvious next optimizations. Uniform overwrites of a multi-level
database are a hard case for leveled compaction, hence the write amplification
of 9.4.

### Compaction on vs off

100,000 random overwrites of 10,000 keys with a 256 KiB write buffer, then 50,000
point hits and one full scan.

| Compaction | Bloom | Put ops/sec | Write amp | Table MiB | Files | Get ops/sec | Get p50 (µs) | Get p99 (µs) | Scan (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on | on | 115,849 | 4.09 | 1.4 | L0:2 L1:5 | 111,184 | 8.77 | 17.16 | 3.5 |
| off | on | 165,856 | 2.32 | 13.5 | L0:74 | 104,205 | 8.97 | 18.68 | 43.6 |
| on | off | 109,715 | 4.06 | 1.4 | L0:2 L1:5 | 41,600 | 25.60 | 29.46 | 3.6 |
| off | off | 197,426 | 2.31 | 13.3 | L0:74 | 14,509 | 51.22 | 273.10 | 43.9 |

- **Compaction costs writes:** write amplification of 4.1 instead of 2.3, and 13 to
  45% less write throughput across the three runs.
- **It pays in space and scans:** about 10 times less disk and 12 times faster full
  scans.
- **Point hits barely change with Bloom filters on:** they hide the 74 overlapping
  tables. Without filters, compaction makes gets 2.9 times faster and cuts p99 from
  273 µs to 29 µs.

Counts, sizes and write amplification were the same or nearly so in all three runs.
Read throughput varied by about 10%, and unsynced write throughput by up to about
30% where compaction or flushes compete with it.

## Testing

265 tests, run under GCC and Clang, ASan and UBSan, and TSan:

- **Fault injection:** logs and tables truncated at every byte and with every bit
  flipped, full disks, failed `fsync`, and writers killed with `SIGKILL`.
- **Oracle fuzzing:** 80,000 random operations per run against `std::map`, with
  snapshots, reopens and simulated crashes.

Crash tests cover process crashes. Power loss is designed for but not simulated.

TSan may need address randomization off: `setarch -R ctest ...`.

## Limitations

- Linux only; keys up to 64 KiB and values up to 64 MiB.
- No group commit, write batches, block cache or compression.
- Every live table stays open, so the open-file limit bounds the database: about
  4 GB with 1,024 files.
