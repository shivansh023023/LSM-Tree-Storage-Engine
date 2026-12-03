# LSM-Tree Storage Engine: Architecture

A crash-safe, embedded key-value store in C++20, similar in structure to
LevelDB and RocksDB. Writes go to a log and an in-memory table, and reach disk
as immutable sorted files that are merged in the background.

This document is the design contract. Only the `Status` class and the build
scaffold exist as of Day 1; everything else here is planned.

## Roadmap

| Day | Deliverable |
| --- | --- |
| 1 | Architecture spec, CMake/Ninja/GoogleTest scaffold, `Status` class and sanity tests |
| 2 | Little-endian encoding and CRC32 checksums |
| 3 | In-memory SkipList MemTable (`Put`, `Get`, `Delete` tombstones, sequence numbers, iterator) |
| 4 | Append-only write-ahead log (WAL) with CRC32 and crash recovery |
| 5 | Per-SSTable Bloom filter |
| 6 | SSTable builder and reader (4 KB data blocks, sparse index, filter block, 48-byte footer) |
| 7 | Compaction engine (K-way merge, atomic rename, tombstone dropping) |
| 8 | Unified `DB` engine (`Open`, `Put`, `Get`, `Delete`, `Scan`, flush, WAL replay) |
| 9 | Interactive CLI and randomized oracle fuzz testing against `std::map` |
| 10 | Benchmark suite (throughput, p50/p99 latency, write amplification, Bloom/compaction A/B) |

## Write path

```
Put / Delete
    |
    v
assign seq_num  ->  append to WAL  ->  insert into Active MemTable
                                              |  (size threshold reached)
                                              v
                                       Immutable MemTable
                                              |  (flush)
                                              v
                                         L0 SSTable
```

1. Each mutation gets the next, strictly increasing `seq_num`.
2. The record is appended to the WAL before the MemTable is changed. If the
   append fails, the MemTable is left untouched and the error is returned.
3. `Delete` writes a tombstone (type `0x00`). It does not remove older versions.
4. A full Active MemTable becomes the Immutable MemTable, and a new Active
   MemTable and WAL take its place.
5. The Immutable MemTable is flushed to an L0 SSTable. Its WAL may be deleted
   only once that SSTable is durable.

## Read path

```
Active MemTable  ->  Immutable MemTable  ->  SSTables, newest to oldest
                                               Bloom Filter
                                                 -> Sparse Index
                                                   -> Data Block
```

The search stops at the first match. A value is returned to the caller; a
tombstone ends the search with `NotFound`. For each SSTable, a negative from the
Bloom filter skips the file. Otherwise the sparse index picks the single data
block that may hold the key.

## On-disk formats

All fixed-width integers are little-endian.

### InternalKey

```
+----------------------+----------------------+
| User Key (variable)  | Tag (uint64_t, LE)   |
+----------------------+----------------------+

Tag = (seq_num << 8) | value_type
```

| `value_type` | Meaning |
| --- | --- |
| `0x00` | Deletion (tombstone) |
| `0x01` | Value |

- `seq_num` is limited to 56 bits.
- **Order:** User Key ascending (unsigned bytewise), then Tag descending. The
  newest version of a key therefore comes first.
- The comparator must split off and decode the 8-byte tag. Running `memcmp` over
  the whole encoded key gives the wrong order, because the tag is little-endian
  and sorts descending.

### WAL record

```
+------------+-------------+-----------+----------------------------------+
| CRC32 (4B) | Length (4B) | Type (1B) | Payload (Length bytes)           |
+------------+-------------+-----------+----------------------------------+

Payload:
+--------------+--------------+-----+--------------+-------+
| seq_num (8B) | key_len (4B) | key | val_len (4B) | value |
+--------------+--------------+-----+--------------+-------+
```

- `Length` is the payload size and excludes the 9-byte header.
- `Type` uses the `value_type` values above. Deletions have `val_len = 0`.
- `CRC32` covers `Length`, `Type` and `Payload`, so a damaged header is detected
  as well.

### SSTable

```
+-----------------------------+  offset 0
| Data Block 0 (~4 KB) | CRC  |
| Data Block 1 (~4 KB) | CRC  |
| ...                         |
+-----------------------------+  filter_offset
| Filter Block (Bloom) | CRC  |
+-----------------------------+  index_offset
| Sparse Index Block   | CRC  |
+-----------------------------+  file_size - 48
| Footer (48 bytes, fixed)    |
+-----------------------------+
```

Data blocks hold entries in InternalKey order. The sparse index has one entry
per data block.

Every block (data, filter and index) is followed by a 4-byte checksum trailer:

```
+---------------------------+------------+
| Block contents (size B)   | CRC32 (4B) |
+---------------------------+------------+
```

- `CRC32` covers the block contents and is stored little-endian.
- Every stored block size, in the footer and in index entries, excludes the
  trailer. The block at `offset` therefore occupies `size + 4` bytes on disk.
- Readers verify the checksum each time a block is read from disk, before
  parsing it. A mismatch or short read is `Corruption`, never `NotFound`.
- The footer has no trailer and stays exactly 48 bytes.

| Footer byte | Field | Size |
| --- | --- | --- |
| 0 | `filter_offset` | 8 |
| 8 | `filter_size` | 8 |
| 16 | `index_offset` | 8 |
| 24 | `index_size` | 8 |
| 32 | padding (zero) | 8 |
| 40 | magic `0x4C534D5452454531` (`"LSMTREE1"`) | 8 |

The magic is stored little-endian like every other integer, so a hex dump shows
its bytes as `1EERTMSL`. A reader opens a file by reading the last 48 bytes. A
short file, a wrong magic or an out-of-range offset is `Corruption`.

## Crash-recovery guarantees

### WAL replay

- Records are replayed in order. A record is accepted only if it is complete,
  its length is plausible and its CRC32 matches.
- At the first torn or corrupt record, replay stops and the file is truncated to
  the end of the last valid record. New appends never follow garbage.
- Nothing after that point is replayed, so recovery always yields a prefix of
  the write history. Damage in the middle of a log therefore also discards the
  valid records after it.
- The next `seq_num` is one more than the highest found in the SSTables and WAL.
- A write survives power loss only if its WAL record was `fsync`ed before the
  write was acknowledged. An append without `fsync` survives a process crash but
  may be lost on power failure.

### SSTable flush and compaction

1. Write the whole output to `<name>.sst.tmp`.
2. `fsync` the temporary file.
3. `rename` it to `<name>.sst`, which is atomic on POSIX.
4. `fsync` the parent directory so that the rename itself is durable.
5. Only then delete the inputs (the flushed WAL or the compacted SSTables).

A crash before step 3 leaves a `.tmp` file, which is deleted on `Open`. A crash
between steps 3 and 5 leaves both output and inputs. Reading both is safe, since
they hold the same versions under the same sequence numbers.

### Tombstone dropping

Compaction may drop a tombstone only if no SSTable outside that compaction can
hold an older version of the key. Otherwise the deleted key would reappear. For
the same reason, when tombstones are dropped, inputs must be deleted so that a
crash midway cannot leave an older value without its tombstone (for example,
oldest input first).
