# LSM-Tree Storage Engine

[![CI](https://github.com/shivansh023023/LSM-Tree-Storage-Engine/actions/workflows/ci.yml/badge.svg)](https://github.com/shivansh023023/LSM-Tree-Storage-Engine/actions/workflows/ci.yml)

A crash-safe, embedded key-value store in C++20, built from scratch with the
architecture of LevelDB and RocksDB. The library has no dependencies beyond the
standard library and POSIX.

## Features

- **Crash safety.** Writes go to a checksummed write-ahead log first, and
  concurrent durable writes share one `fsync` (group commit). Flushes and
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
- **Block cache.** A sharded LRU cache of verified blocks; a hit costs no system
  call and no checksum.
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

Reproduce with `./build-release/lsm_bench` (about 25 seconds). Pass `--dir=<path>`
if your temporary directory is in memory, where syncing costs nothing.

Setup: AMD Ryzen 7 7840HS laptop (`powersave` governor), Samsung MZVL41T0HBLB NVMe
drive with ext4, Pop!_OS 24.04 with Linux 7.2.6, GCC 13.3 with `-O3 -DNDEBUG`. One
client thread except in the group-commit section, 16-byte keys, 100-byte values. All data fits in the page cache, so
reads without the block cache measure CPU cost, not the drive.

### v1.1 progression

Point reads of 300,000 stored keys (section 3 below). Three builds ran alternately,
three times each, on the same machine and data; each column is the run with the
median Get throughput.

| Build | Get ops/sec | Get p50 (µs) | Get p99 (µs) | Mixed 80/20 ops/sec |
| --- | ---: | ---: | ---: | ---: |
| v1.0: software CRC32C | 111,299 | 8.66 | 16.93 | 126,528 |
| + SSE4.2 CRC32C | 449,899 | 2.08 | 4.47 | 382,962 |
| + 32 MiB block cache | 640,292 | 1.17 | 4.96 | 458,573 |
| **Total** | **5.8x** | **7.4x** | 3.4x | **3.6x** |

- **SSE4.2 CRC32C:** every block read verifies a CRC32C over about 4 KiB. The
  table-driven software CRC took 7.1 µs of each 9 µs read; the SSE4.2 `crc32`
  instruction takes 0.34 µs. It is chosen at run time on x86-64, other CPUs keep
  the software version, and both give identical checksums.
- **Block cache:** recently read blocks stay in memory once verified, in a 16-way
  sharded LRU cache. A hit needs neither a `pread` nor a checksum. These Gets start
  with a cold cache, which reaches 81% hits over the run; the p99 is set by the
  misses, and so does not improve. Section 5 measures a warm cache.

### Writes: the cost of `fsync`

| Workload | Puts | Ops/sec | p50 (µs) | p99 (µs) | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: |
| Sequential, sync=false | 200,000 | 754,530 | 0.97 | 3.34 | 3.27 |
| Random, sync=false | 200,000 | 650,010 | 1.18 | 3.54 | 4.31 |
| Sequential, sync=true | 3,000 | 1,010 | 957.76 | 1315.23 | 2.32 |
| Random, sync=true | 3,000 | 1,015 | 958.30 | 1244.10 | 2.32 |

With one thread, a synced write is about 640 to 750 times slower than an unsynced
one, as each waits for its own `fsync`. Concurrent writers share them; see
[group commit](#concurrent-durable-writes-group-commit). Unsynced writes survive
a process crash, but the latest may be lost on power failure.

Write amplification is (WAL + table bytes) / user bytes, after a final flush. The
3,000-write runs only ever flush once, so compaction is not in their figure.

### Missing keys: Bloom filters

300,000 stored keys; lookups of absent keys that fall between them.

| Bloom filter | Gets | Ops/sec | p50 (µs) | p99 (µs) | Skips | Skip rate | Block reads | Levels |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on (10 bits/key) | 100,000 | 2,993,672 | 0.22 | 2.92 | 355,245 | 99.67% | 1,166 | L0:2 L1:4 L2:32 |
| off | 100,000 | 324,875 | 2.60 | 8.63 | 0 | 0.00% | 20,926 | L0:2 L1:4 L2:32 |

The filters answer over 99% of table lookups and make missing-key reads **9.2
times faster**. Without filters, the block cache absorbs most of the block reads.
The p99 with filters is the cost of false positives, which still read a block.

### Point hits and mixed workload

300,000 stored keys, chosen uniformly, starting with a cold block cache; mixed is
80% Get and 20% Put.

| Workload | Ops | Ops/sec | p50 (µs) | p99 (µs) | Block reads | Write amp |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Get hits | 100,000 | 640,292 | 1.17 | 4.96 | 19,455 | - |
| Mixed, all | 500,000 | 458,573 | - | - | 98,200 | 9.42 |
| Mixed, Get | 399,955 | - | 1.67 | 5.79 | - | - |
| Mixed, Put | 100,045 | - | 1.31 | 4.60 | - | - |

Uniform overwrites of a multi-level database are a hard case for leveled
compaction, hence the write amplification of 9.4.

### Compaction on vs off

100,000 random overwrites of 10,000 keys with a 256 KiB write buffer, then 50,000
point hits and one full scan. All the tables fit in the block cache.

| Compaction | Bloom | Put ops/sec | Write amp | Table MiB | Files | Get ops/sec | Get p50 (µs) | Get p99 (µs) | Scan (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on | on | 164,148 | 4.09 | 1.4 | L0:2 L1:5 | 1,438,002 | 0.60 | 2.02 | 0.6 |
| off | on | 245,156 | 2.32 | 13.5 | L0:74 | 1,047,667 | 0.76 | 4.31 | 19.4 |
| on | off | 168,003 | 4.06 | 1.4 | L0:2 L1:5 | 745,952 | 1.26 | 3.00 | 0.6 |
| off | off | 218,096 | 2.31 | 13.3 | L0:74 | 260,911 | 2.71 | 16.80 | 19.1 |

- **Compaction costs writes:** write amplification of 4.1 instead of 2.3, and 23 to
  33% less write throughput across the three runs.
- **It pays in space and scans:** about 10 times less disk and 32 times faster full
  scans.
- **It speeds up point hits,** by 1.4 times with Bloom filters and 2.9 times
  without, where it also cuts the p99 from 17 µs to 3 µs.

### Block cache on vs off

| Cache | Workload | Ops | Ops/sec | p50 (µs) | p99 (µs) | Hit rate | Block reads |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 32.0 MiB | Uniform Gets | 100,000 | 645,024 | 1.23 | 4.57 | 86.3% | 14,002 |
| 32.0 MiB | Skewed Gets | 100,000 | 1,115,484 | 0.76 | 3.44 | 98.5% | 1,510 |
| 32.0 MiB | Mixed 80/20 (Get latency) | 200,000 | 480,329 | 1.71 | 5.55 | 79.6% | 33,001 |
| off | Uniform Gets | 100,000 | 423,074 | 2.17 | 5.09 | - | 101,989 |
| off | Skewed Gets | 100,000 | 508,761 | 1.74 | 4.29 | - | 102,150 |
| off | Mixed 80/20 (Get latency) | 200,000 | 364,776 | 2.60 | 6.12 | - | 161,607 |

The tables hold 36.7 MiB, a little more than the default 32 MiB cache.

- **Uniform Gets:** 1.5 times the throughput at an 86% hit rate, with the p50 down
  from 2.17 to 1.23 µs.
- **Skewed Gets:** 2.2 times the throughput at a 98.5% hit rate, as a hot set fits.
- **Mixed:** 1.3 times. Puts start new tables, whose blocks the cache does not yet
  hold.
- **Tail latency** barely moves, since it is set by the misses.

Counts, sizes and write amplification were the same in all runs. Across the three
runs of each build, read throughput varied by about 5 to 15%, and unsynced writes
by up to 20%. One run of the SSE4.2 build was 8 to 24% slower on reads, probably
from other work on the machine at the time.

### Concurrent durable writes: group commit

Each thread does 1,500 Puts with `sync=true`, to keys of its own. Writers queue up,
and the first in line writes everything queued behind it in one WAL write with one
`fsync`. No write returns before the `fsync` that covers it.

| Threads | Puts | Ops/sec | p50 (µs) | p99 (µs) | fsyncs | Puts per fsync |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,500 | 931 | 973.3 | 4325.7 | 1,500 | 1.0 |
| 2 | 3,000 | 1,400 | 1053.5 | 6259.0 | 2,000 | 1.5 |
| 4 | 6,000 | 2,301 | 1939.3 | 7431.5 | 2,433 | 2.5 |
| 8 | 12,000 | 4,046 | 1971.1 | 7605.5 | 2,765 | 4.3 |
| 16 | 24,000 | 7,892 | 2035.3 | 7487.2 | 2,789 | 8.6 |
| 32 | 48,000 | 15,117 | 2113.6 | 7605.7 | 2,800 | 17.1 |

- **Throughput scales with the number of writers:** 4.3 times at 8 threads, 8.5
  times at 16 and 16 times at 32, because each `fsync` covers more writes.
- **Latency stays near two `fsync`s.** A writer that arrives during an `fsync`
  waits for it, then joins the next group. That is also why each `fsync` covers
  about half the writers.
- **Tail latency follows the drive:** the p99 ranged from 2.4 to 10.6 ms between
  runs, at every thread count. Puts per `fsync` stayed within 5%, and throughput
  at 16 threads ranged from 7,278 to 8,804 ops/sec over six runs.
- **Cost:** the write queue adds about 0.09 µs (7%) to a single-threaded unsynced
  Put, measured against the previous build. The tables above were measured before
  group commit, and do not include it.

## Testing

290 tests, run under GCC and Clang, ASan and UBSan, and TSan:

- **Fault injection:** logs and tables truncated at every byte and with every bit
  flipped, full disks, failed `fsync`, and writers killed with `SIGKILL`.
- **Oracle fuzzing:** 80,000 random operations per run against `std::map`, with
  snapshots, reopens and simulated crashes.

Crash tests cover process crashes. Power loss is designed for but not simulated.

TSan may need address randomization off: `setarch -R ctest ...`.

## Limitations

- Linux only; keys up to 64 KiB and values up to 64 MiB.
- No write batches or compression. Hardware CRC32C on x86-64 only.
- Every live table stays open, so the open-file limit bounds the database: about
  4 GB with 1,024 files.
