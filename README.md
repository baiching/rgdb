# rgdb

rgdb is an experimental database engine written in C11, built around a
disk-backed B+ tree and a write-ahead log.

It is a work in progress focused on storage correctness: checksummed pages and
WAL records, crash recovery, page cache writeback gating, and explicit on-disk
encoding. The engine runs on Windows, Linux, and macOS through a small portable
VFS layer.

## Features

- Persistent disk B+ tree with transactions
- Full-page after-image WAL with CRC32C checksums
- Ring-log WAL substrate with bounded capacity
- CLOCK page cache with pinning and writeback gating
- Dual-superblock checkpoints and recovery
- Portable VFS covering Windows, Linux, and macOS
- Fault-injection and crash-consistency tests

## Build

Requires CMake and a C11 compiler.

```sh
cmake --preset x64-debug
cmake --build --preset x64-debug
```

Run the test suite:

```sh
ctest --preset x64-debug --output-on-failure
```

## Documentation

The storage format, durability rules, and recovery contract are described in
[docs/STORAGE_SPEC.md](docs/STORAGE_SPEC.md).

## Status

Early development. On-disk formats and APIs may change.

## License

See [LICENSE.txt](LICENSE.txt).
