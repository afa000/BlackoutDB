# BlackoutDB

A small storage engine in C++20, built to be tested against simulated power loss.

**Status: early development.** Only the file layer exists. There is no database yet.

## The goal

Killing a program does not test what happens when the power goes out. The operating system survives
the kill and still writes the program's data to disk. BlackoutDB sends all disk access through one
interface, [`File`](src/file.h), so that a simulated disk can take the place of the real one, cut the
power at any operation, and check what the database recovers.

## Roadmap

- [x] File layer: positioned reads and writes, explicit sync, errors reported to the caller
- [ ] Append-only log with checksums and recovery
- [ ] Power-loss simulator, checked against deliberately introduced bugs
- [ ] Pages, buffer pool and B+ tree
- [ ] Transactions and checkpoints
- [ ] Group commit and benchmarks

## Build and test

Requires Linux (or WSL). On Ubuntu 24.04:

```bash
sudo apt install build-essential clang cmake ninja-build libgtest-dev
scripts/test.sh
```

This builds and tests three configurations at the same time: GCC and Clang with AddressSanitizer and
UndefinedBehaviorSanitizer, and an optimized GCC build.
