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
  CRC32C, computed with SSE4.2 instructions where available. A damaged block is an
  error, never a missing key.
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

Reproduce with `./build-release/lsm_bench` (about 20 seconds). Pass `--dir=<path>`
if your temporary directory is in memory, where syncing costs nothing.

Setup: AMD Ryzen 7 7840HS laptop (`powersave` governor), Samsung MZVL41T0HBLB NVMe
drive with ext4, Pop!_OS 24.04 with Linux 7.2.6, GCC 13.3 with `-O3 -DNDEBUG`. One
client thread, 16-byte keys, 100-byte values. All data fits in the page cache, so
reads measure CPU cost, not the drive.

### Hardware CRC32C (v1.1)

Every block read verifies a CRC32C over about 4 KiB. With a table-driven software
CRC, that check took 7.1 µs of a 9.2 µs point read. It now uses the SSE4.2 `crc32`
instruction on x86-64, chosen at run time, and takes 0.34 µs. Other CPUs keep the
software version. Both produce identical checksums, so the file format is
unchanged.

The two builds below ran alternately, three times each, on the same machine and
data. Each column is the run with the median Get-hit throughput.

| Metric | Software CRC | SSE4.2 CRC | Speedup |
| --- | ---: | ---: | ---: |
| Get hits, ops/sec | 103,970 | 411,530 | 3.96x |
| Get hits, p50 (µs) | 9.21 | 2.28 | 4.0x |
| Get hits, p99 (µs) | 18.07 | 4.72 | 3.8x |
| Mixed 80/20, ops/sec | 114,902 | 368,857 | 3.2x |
| Mixed, Get p50 / p99 (µs) | 9.67 / 18.97 | 2.65 / 5.90 | 3.6x / 3.2x |
| Missing keys, Bloom off, ops/sec | 31,944 | 156,887 | 4.9x |
| Missing keys, Bloom on, p99 (µs) | 9.26 | 2.50 | 3.7x |

Get-hit throughput stayed within 2% across the three runs of each build. Unsynced
writes were 7 to 20% faster in five of six paired runs, plausibly from cheaper WAL
record checksums, but one run showed no gain, so treat that as noise-prone. Synced
writes stayed at about 1,000 ops/sec, as the `fsync` dominates them.

The tables below are the full results of that SSE4.2 run.

### Writes: the cost of `fsync`

| Workload | Puts | Ops/sec | p50 (µs) | p99 (µs) | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sequential, sync=false | 200,000 | 754,606 | 0.98 | 3.26 | 3.27 |
| Random, sync=false | 200,000 | 579,473 | 1.27 | 4.22 | 4.31 |
| Sequential, sync=true | 3,000 | 997 | 979.95 | 1352.50 | 2.32 |
| Random, sync=true | 3,000 | 1,001 | 967.80 | 1330.57 | 2.32 |

A synced write is about 580 to 760 times slower than an unsynced one, as every
write waits for its own `fsync` (there is no group commit). Unsynced writes survive
a process crash, but the latest may be lost on power failure.

Write amplification is (WAL + table bytes) / user bytes, after a final flush. The
3,000-write runs only ever flush once, so compaction is not in their figure.

### Missing keys: Bloom filters

300,000 stored keys; lookups of absent keys that fall between them.

| Bloom filter | Gets | Ops/sec | p50 (µs) | p99 (µs) | Skips | Skip rate | Block reads | Levels |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on (10 bits/key) | 100,000 | 2,784,401 | 0.23 | 2.50 | 355,245 | 99.20% | 2,848 | L0:2 L1:4 L2:32 |
| off | 100,000 | 156,887 | 6.28 | 10.74 | 0 | 0.00% | 358,093 | L0:2 L1:4 L2:32 |

The filters answer 99.2% of table lookups, avoid 99.2% of block reads and make
missing-key reads **17.7 times faster**. That gain was 56 times with the software
CRC: cheaper block reads leave the filters less to save. The p99 is the cost of
the false positives, which still read a block.

### Point hits and mixed workload

300,000 stored keys, chosen uniformly; mixed is 80% Get and 20% Put.

| Workload | Ops | Ops/sec | p50 (µs) | p99 (µs) | Block reads | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Get hits | 100,000 | 411,530 | 2.28 | 4.72 | 101,967 | - |
| Mixed, all | 500,000 | 368,857 | - | - | 403,224 | 9.42 |
| Mixed, Get | 399,955 | - | 2.65 | 5.90 | - | - |
| Mixed, Put | 100,045 | - | 1.33 | 5.13 | - | - |

A hit reads about one block. A block cache is the next optimization for reads.
Uniform overwrites of a multi-level database are a hard case for leveled
compaction, hence the write amplification of 9.4.

### Compaction on vs off

100,000 random overwrites of 10,000 keys with a 256 KiB write buffer, then 50,000
point hits and one full scan.

| Compaction | Bloom | Put ops/sec | Write amp | Table MiB | Files | Get ops/sec | Get p50 (µs) | Get p99 (µs) | Scan (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on | on | 158,598 | 4.09 | 1.4 | L0:2 L1:5 | 596,890 | 1.56 | 3.31 | 0.9 |
| off | on | 241,415 | 2.32 | 13.5 | L0:74 | 482,726 | 1.80 | 5.22 | 18.9 |
| on | off | 173,115 | 4.06 | 1.4 | L0:2 L1:5 | 253,517 | 4.01 | 5.97 | 0.9 |
| off | off | 248,614 | 2.31 | 13.3 | L0:74 | 86,067 | 8.14 | 51.79 | 19.3 |

- **Compaction costs writes:** write amplification of 4.1 instead of 2.3, and 30 to
  35% less write throughput across the three runs.
- **It pays in space and scans:** about 10 times less disk and 21 times faster full
  scans.
- **Bloom filters hide most of the difference for point hits.** With them, 74
  overlapping tables cost only 19% of Get throughput. Without them, compaction makes
  Gets 2.9 times faster and cuts p99 from 52 µs to 6 µs.

Counts, sizes and write amplification were the same in all runs. Timings varied
by about 2 to 10% for reads, and by up to 25% for unsynced writes, where flushes
and compactions compete with them.

## Testing

270 tests, run under GCC and Clang, ASan and UBSan, and TSan:

- **Fault injection:** logs and tables truncated at every byte and with every bit
  flipped, full disks, failed `fsync`, and writers killed with `SIGKILL`.
- **Oracle fuzzing:** 80,000 random operations per run against `std::map`, with
  snapshots, reopens and simulated crashes.

Crash tests cover process crashes. Power loss is designed for but not simulated.

TSan may need address randomization off: `setarch -R ctest ...`.

## Limitations

- Linux only; keys up to 64 KiB and values up to 64 MiB.
- No group commit, write batches, block cache or compression. Hardware CRC32C on
  x86-64 only.
- Every live table stays open, so the open-file limit bounds the database: about
  4 GB with 1,024 files.
