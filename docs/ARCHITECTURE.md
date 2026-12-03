# LSM-Tree Storage Engine: Architecture (format v1)

A crash-safe, embedded key-value store in C++20, similar in structure to
LevelDB and RocksDB. Writes go to a log and an in-memory table, and reach disk
as immutable sorted files that are merged in the background.

This document is the design contract. Components arrive in roadmap order, so it
describes parts of the engine that are not built yet.

## Roadmap

| Day | Deliverable |
| --- | --- |
| 1 | Architecture spec, CMake/Ninja/GoogleTest scaffold, `Status` class and sanity tests |
| 2 | Little-endian fixed-width and varint encoding, CRC32C checksums |
| 3 | In-memory SkipList MemTable (`Put`, `Get`, `Delete` tombstones, sequence numbers, iterator) |
| 4 | Append-only write-ahead log (WAL) with CRC32C and crash recovery; `MANIFEST` log |
| 5 | Per-SSTable Bloom filter |
| 6 | SSTable builder and reader (4 KB data blocks, sparse index, filter block, 48-byte footer) |
| 7 | Compaction engine (leveled, K-way merge, `MANIFEST` commit, tombstone dropping) |
| 8 | Unified `DB` engine (`Open`, `Put`, `Get`, `Delete`, `Scan`, flush, WAL and `MANIFEST` replay) |
| 9 | Interactive CLI and randomized oracle fuzz testing against `std::map` |
| 10 | Benchmark suite (throughput, p50/p99 latency, write amplification, Bloom/compaction A/B) |

## Limits and options

| Item | v1 value |
| --- | --- |
| User key | 1 byte to 64 KiB; empty keys are `InvalidArgument` |
| Value | 0 bytes to 64 MiB |
| `seq_num` | 56 bits, starting at 1 |
| MemTable flush threshold | 4 MiB (default) |
| Data block target | 4 KiB |
| Compaction output file target | 4 MiB (default) |
| Bloom filter | 10 bits per key, 7 probes |
| `WriteOptions::sync` | `true` (default) |

Not in v1: prefix compression, block compression, and `WriteBatch`.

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
2. The record is appended to the WAL, and `fsync`ed if `WriteOptions::sync` is
   set, before the MemTable is changed. The new `seq_num` becomes visible to
   readers only after the insert.
3. `Delete` writes a tombstone (type `0x00`). It does not remove older versions.
4. A full Active MemTable becomes the Immutable MemTable, and a new Active
   MemTable and WAL take its place. See [WAL rotation](#wal-rotation).
5. The Immutable MemTable is flushed to an L0 SSTable. Its WAL may be deleted
   only once that SSTable is committed to the `MANIFEST`.

**Backpressure:** a write blocks while the Active MemTable is full and the
Immutable MemTable is still flushing, or while L0 holds 12 or more files.

**Write errors:** after any WAL write or `fsync` failure, the DB rejects all
further writes until it is reopened. A partial record may be on disk, so
appending after it could lose later writes. `fsync` is never retried, because
the kernel may drop the dirty pages and then report success. The outcome of the
failed write itself is indeterminate: it may or may not appear after reopening.
A flush or compaction I/O error also rejects further writes.

## Read path

```
Active MemTable  ->  Immutable MemTable  ->  L0, newest to oldest  ->  L1, L2, ...
                                             (each SSTable: Bloom Filter
                                                -> Sparse Index -> Data Block)
```

A lookup seeks `(user_key, snapshot_seq)` and stops at the first version with
`seq_num <= snapshot_seq`. A value is returned; a tombstone gives `NotFound`.

- L0 files may overlap and are searched in descending file number.
- In L1 and deeper, files do not overlap, so at most one file per level is read.
- A Bloom filter negative skips the file.
- Any checksum failure on the path is returned as `Corruption`. It is never
  treated as `NotFound`.

## Concurrency

- One mutex serializes writers.
- Readers take a `shared_ptr` snapshot of the MemTables and the current file set
  (the "version"), and then read without any lock. A compacted file is deleted
  only once no such snapshot refers to it.
- One background thread runs flushes and compactions. Flushes have priority.
- `Scan` pins a `seq_num` and a version, so it sees one consistent state.

## Encoding

- Fixed-width integers (`fixed32`, `fixed64`) are little-endian. They are used
  in the WAL, block trailers, footer and InternalKey tag.
- `varint32` and `varint64` are base-128, least significant group first, at most
  5 and 10 bytes. They are used in SSTable blocks and the `MANIFEST`. Truncated
  or overflowing varints are rejected.
- A *length-prefixed slice* is a `varint32` length followed by that many bytes.
- Checksums are **CRC32C** (Castagnoli, reflected polynomial `0x82F63B78`).
- **Every checksum stored on disk is masked:**
  `rotr32(crc, 15) + 0xA282EAD8 (mod 2^32)`. This avoids weak results when a CRC
  is computed over data that itself contains CRCs. "CRC" below means the masked
  value as a `fixed32`.

## On-disk formats

### Database directory

| File | Contents |
| --- | --- |
| `LOCK` | Held with `flock(LOCK_EX \| LOCK_NB)` while the DB is open |
| `CURRENT` | Name of the live `MANIFEST`, followed by a newline |
| `MANIFEST-<number>` | Log of version edits |
| `<number>.wal` | Write-ahead log |
| `<number>.sst` | SSTable |
| `*.tmp` | Incomplete output; deleted on `Open` |

File numbers come from one increasing counter and are never reused.

### InternalKey

```
+----------------------+----------------------+
| User Key (variable)  | Tag (fixed64)        |
+----------------------+----------------------+

Tag = (seq_num << 8) | value_type
```

| `value_type` | Meaning |
| --- | --- |
| `0x00` | Deletion (tombstone) |
| `0x01` | Value |

- **Order:** User Key ascending (unsigned bytewise), then Tag descending. The
  newest version of a key therefore comes first.
- The comparator must split off and decode the 8-byte tag. Running `memcmp` over
  the whole encoded key gives the wrong order, because the tag is little-endian
  and sorts descending.
- A lookup at `snapshot_seq` seeks the tag `(snapshot_seq << 8) | 0x01`, the
  largest tag with that sequence number.

### Log record

The WAL and the `MANIFEST` share this framing:

```
+----------+-------------+-----------+--------------------------+
| CRC (4B) | Length (4B) | Type (1B) | Payload (Length bytes)   |
+----------+-------------+-----------+--------------------------+
```

`Length` is the payload size and excludes the 9-byte header. The CRC covers
`Length`, `Type` and `Payload`. `Length` is checked against the remaining file
size before anything is allocated.

### WAL payload

```
+--------------+--------------+-----+--------------+-------+
| seq_num (8B) | key_len (4B) | key | val_len (4B) | value |
+--------------+--------------+-----+--------------+-------+
```

- `Type` uses the `value_type` values above. Deletions have `val_len = 0`.
- A valid record satisfies `key_len + val_len + 16 == Length` (computed in 64
  bits), respects the key and value limits, and has a `seq_num` greater than
  that of the record before it.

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

#### Block trailer

Every block (data, filter and index) is followed by a 4-byte CRC of its
contents. Every stored block size excludes the trailer, so the block at `offset`
occupies `size + 4` bytes on disk. Readers verify the CRC each time a block is
read from disk, before parsing it. A mismatch or short read is `Corruption`.

Blocks are contiguous: data blocks start at offset 0 in index order, followed by
the filter, the index and the footer with no gaps. Data blocks are never empty.
Readers check this, and that index keys increase, when opening the file.

#### Data block

Entries in InternalKey order, back to back:

```
[klen varint32][vlen varint32][InternalKey, klen bytes][value, vlen bytes]
```

`klen` includes the 8-byte tag. A block is closed once its contents reach 4 KiB.
An entry never spans blocks, so a large value makes a large block.

#### Sparse index block

One entry per data block, in order:

```
[klen varint32][last InternalKey in block][offset varint64][size varint64]
```

A lookup reads the block of the first index entry whose key is greater than or
equal to the target InternalKey. Versions of one user key may span blocks;
because index keys are full InternalKeys, that block still holds the first
entry at or after the target.

#### Filter block

```
[bit array][num_probes (1B)]
```

- Built over distinct **user keys**, since a lookup does not know the stored tag.
- With `n` distinct key hashes and `b` bits per key (default 10, limited to 1 to
  64), `nbits = max(64, n * b)`, rounded up to a multiple of 8.
- `num_probes = clamp(round(b * ln 2), 1, 30)`, which is 7 by default. Readers
  take it from the block.
- A filter of fewer than 9 bytes, or with `num_probes` outside 1 to 30, is
  malformed. It must never cause a file to be skipped.
- A table written with filtering disabled has 8 bytes of `0xFF` and one probe,
  which matches every key.
- Hash: 64-bit FNV-1a (offset basis `0xCBF29CE484222325`, prime
  `0x100000001B3`), then the MurmurHash3 finalizer:
  `h ^= h >> 33; h *= 0xFF51AFD7ED558CCD; h ^= h >> 33;
  h *= 0xC4CEB9FE1A85EC53; h ^= h >> 33`.
- Probe `i` in `[0, num_probes)` is bit `(h1 + i * h2) mod nbits` in 64-bit
  arithmetic, where `h1` is the low 32 bits of `h` and `h2` the high 32 bits with
  the lowest bit set. Bit `b` is `byte[b / 8] & (1 << (b % 8))`.
- `std::hash` must not be used: it is not stable across builds.

#### Footer

| Byte | Field | Size |
| --- | --- | --- |
| 0 | `filter_offset` | 8 |
| 8 | `filter_size` | 8 |
| 16 | `index_offset` | 8 |
| 24 | `index_size` | 8 |
| 32 | `format_version` (1) | 4 |
| 36 | CRC of footer bytes 0 to 35 | 4 |
| 40 | magic `0x4C534D5452454531` (`"LSMTREE1"`) | 8 |

The magic is little-endian like every other integer, so a hex dump shows its
bytes as `1EERTMSL`. A short file, wrong magic, bad CRC, unknown version or
out-of-range block is `Corruption`.

### MANIFEST

The `MANIFEST` is the only authority on which SSTables are live and at what
level. Each log record has `Type = 0x01` and holds one *version edit*: a sequence
of fields, each a `varint32` field tag followed by its body.

| Field tag | Field | Body |
| --- | --- | --- |
| 1 | `log_number` | varint64; WALs with a lower number are obsolete |
| 2 | `next_file_number` | varint64 |
| 3 | `last_sequence` | varint64; highest `seq_num` in any committed SSTable |
| 4 | `deleted_file` | level varint32, file number varint64 |
| 5 | `new_file` | level varint32, file number varint64, file size varint64, smallest and largest InternalKey as length-prefixed slices |

An unknown field tag, or fields 1 to 3 repeated in one edit, make it invalid.
Within an edit, deletions apply before additions. Fields 1 to 3 never decrease,
and every file number is below `next_file_number`. An edit that breaks this, or
the level invariants, is `Corruption`. Appending and `fsync`ing one edit commits
a whole flush or compaction atomically, whatever its number of files.

## Compaction

Leveled, with 7 levels (L0 to L6).

| Level | Contents | Compacted when |
| --- | --- | --- |
| L0 | Flushed files, may overlap | 4 files |
| L1 | Non-overlapping by user key | Over 16 MiB |
| L2 to L5 | Non-overlapping by user key | Over 10x the level above |
| L6 | Non-overlapping by user key | Never |

- Inputs are the chosen files in level N and every overlapping file in N+1. For
  L0, the choice starts from the oldest file and is expanded to every L0 file that
  overlaps its key range, until the range stops growing.
- Outputs are cut at the target size, but never between versions of one user key.
- The picker is isolated from the merge. v1 takes the level furthest over its
  limit and rotates through that level's key range.
- A version may be dropped if a newer version of the same key has
  `seq_num <= oldest_snapshot`.
- A tombstone may be dropped if its `seq_num <= oldest_snapshot` and no level
  deeper than the output level has a file whose range covers the key.
- `oldest_snapshot` is the lowest pinned `seq_num`, or the last visible one if
  none is pinned.

## Crash-recovery guarantees

### Durability

- A write acknowledged with `sync = true` survives process crash and power loss.
- A write acknowledged with `sync = false` survives a process crash, but may be
  lost on power failure.
- Recovery yields a prefix of the write history that includes every write
  acknowledged with `sync = true`, or `Open` fails. It never silently skips a
  write in the middle.

### WAL rotation

1. `fsync` the old WAL, whatever the `sync` setting.
2. Create the new WAL and `fsync` the directory.
3. Direct writes to the new WAL.

Every WAL except the newest is therefore complete.

### WAL replay

WALs numbered `log_number` or higher are replayed in ascending order.

- A record is accepted only if it is complete, its CRC matches and it passes the
  payload checks.
- **Invalid record in an older WAL:** `Open` fails with `Corruption`.
- **Invalid record in the newest WAL:** the rest of the file is scanned, byte by
  byte, for a valid record whose `seq_num` is greater than the last one replayed.
  - None found: it is a torn tail. The file is truncated after the last valid
    record and `fsync`ed.
  - Found: it is mid-log corruption. `Open` fails with `Corruption` and the file
    is left untouched.

The check errs toward failing. With `sync = false`, power loss can persist later
pages before earlier ones, and that is reported as corruption too. Damage to the
very last record cannot be told apart from a torn write and is truncated.

### SSTable flush and compaction

1. Write each output to `<number>.sst.tmp`, then `fsync` it.
2. `rename` it to `<number>.sst`, which is atomic on POSIX.
3. `fsync` the directory.
4. Append the version edit to the `MANIFEST` and `fsync` it. **This is the
   commit point.**
5. Delete the inputs, once no reader uses them. A flushed WAL is kept until the
   *next* edit is durable: damage to the last edit cannot be told apart from a
   torn write, and replaying the WAL then restores what the edit held.

A crash before step 4 leaves unlisted outputs, and a crash after it leaves
unlisted inputs. `Open` deletes both, so deleted keys cannot reappear and the
order of deletion does not matter.

If step 4 fails, the edit may or may not be durable. Neither inputs nor outputs
are deleted, and writes are rejected until reopen.

### Open

1. Create the directory if needed, then take `LOCK`. If it is held, return
   `IOError`.
2. Read `CURRENT` and replay its `MANIFEST`. A torn final edit was never
   committed and is dropped; an invalid edit followed by a valid one is
   `Corruption`. The first edit is a full snapshot and must be valid. A listed
   SSTable that is missing or has the wrong size is `Corruption`. A missing
   `CURRENT` means a new DB only if the directory holds no `.sst` and no
   non-empty `.wal`; otherwise it is `Corruption`.
3. Set the next file number above both `next_file_number` and every number found
   on disk. Write a new `MANIFEST` whose first edit is the complete state,
   `fsync` it and the directory, then point `CURRENT` at it with `.tmp`, `fsync`,
   `rename` and directory `fsync`.
4. Replay the WALs, skipping records at or below `last_sequence`, which are
   already in SSTables. The rest must continue from it without a gap, and the WAL
   named by `log_number` must exist; otherwise it is `Corruption`. Once all of
   them are read, write the recovered entries to an L0 SSTable. Set the next
   `seq_num` to one more than the highest seen.
5. Create a new WAL and commit one edit with its number as `log_number`, the
   SSTable and the new `last_sequence`.
6. Delete `.tmp` files and every `.sst`, `.wal` and `MANIFEST` that is not live.

Creating a new DB follows steps 3 and 5. A crash during that first creation can
leave a `MANIFEST` and an empty WAL without `CURRENT`, which step 2 still treats
as new.
