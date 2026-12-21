# rgdb

C11 experimental database engine. The storage engine is being made reliable
under the storage-engine reliability program; the authoritative contract is
[docs/STORAGE_SPEC.md](docs/STORAGE_SPEC.md).

## Layout

- `src/include/`: public headers, mirroring the directory structure of `src/`.
- `src/os/`: portable VFS (`os_vfs`) with win32, linux, and mac backends.
- `src/storage/`: storage engine over the VFS:
  - `clock_lru.c` — CLOCK page cache with pinning and writeback gating;
  - `mwal.c` — VFS-backed single-writer ring WAL substrate;
  - `wal.c` — full-page after-image WAL records with checksums;
  - `pager.c` — page/metadata transactions, allocator, and checkpoints;
  - `bptree_disk.c` — persistent B+ tree (the sole B-tree implementation).
- `src/`: `rgdb` executable (parser smoke driver) and common utilities.
- `test/`: VFS and storage tests, registered with CTest.
- `lib/parser/`: precompiled PostgreSQL parser (`pg_query`).

The legacy `pageCache`, `page_allocator`, `bplustree` skeleton / vendored
`bptree.h`, and unused mimalloc option have been removed. `mwal` now goes
through `os_vfs`; there is no private I/O path.

## Build and test

```sh
cmake --preset x64-debug        # or configure with your generator
cmake --build --preset x64-debug
ctest --preset x64-debug --output-on-failure
```

Tests: `test_vfs`, `test_clock_lru`, `test_mwal`, `test_pager_btree`. Each
runs in its own working directory under `<build>/test-work/<test>` so parallel
CTest runs do not collide.
