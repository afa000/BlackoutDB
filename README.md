# BlackoutDB

A small storage engine in C++20, built to be tested against simulated power loss.

**Status: early development.** There is a small key-value store that recovers from its log. It has not been
tested against simulated power loss yet.

## The goal

Killing a program does not test what happens when the power goes out. The operating system survives
the kill and still writes the program's data to disk. BlackoutDB sends all disk access through one
interface, [`File`](src/file.h), so that a simulated disk can take the place of the real one, cut the
power at any operation, and check what the database recovers.

## How it works today

[`Store`](src/store.h) keeps every value in memory and appends each change to a [`Log`](src/log.h).
`put` returns only after the change is synced. Opening the store replays the log, stops at the first
incomplete or damaged record, and removes everything from there on.

Current limits:

- All data must fit in memory, and the log never shrinks.
- One process, one thread, one change at a time.
- If a record in the middle of the log is damaged, the intact records after it are discarded too. The
  store reports how many bytes it discarded, but it cannot tell damage from an interrupted write.

## Roadmap

- [x] File layer: positioned reads and writes, explicit sync, errors reported to the caller
- [x] Append-only log with checksums and recovery, and a small key-value store on top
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
