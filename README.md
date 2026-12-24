# BlackoutDB

A small key-value storage engine in C++20, tested by cutting the power at every step.

Killing a program does not test what happens when the power goes out. The operating system survives
the kill and still writes the program's data to disk. A real power failure can lose, reorder or tear
every write that was not synced. BlackoutDB sends all disk access through one
[interface](src/file.h), so a simulated disk can take the place of the real one, cut the power during
any operation, and check what the engine recovers.

It has a B+ tree with transactions, for data larger than memory, that several threads can use at once,
and a simpler log-based store.

**Status: a learning project, not for production.** Everything described here works and is tested.

## The simulator

For each random workload, the [search](sim/crash_search.h) crashes the engine during every disk
operation. It restarts, and then crashes it again during every operation of the next run, including
recovery itself. Each crash is tried both as a power failure and as a killed process. After every
restart it checks one rule:

> The recovered data must match some moment in the history of changes, no older than the last
> confirmed change. Whatever was recovered counts as confirmed from then on.

It tests the log, the store and the B+ tree. For the tree it keeps only two pages in memory and uses
large entries, so that pages are evicted, split and merged all the time while the crashes happen.

Searching 300 seeds covers 1.0 million scenarios with 3.0 million crashes, and takes about 60 seconds on
an i7-12700K. No failures are known.

### Can it find bugs?

[`scripts/planted_bugs.py`](scripts/planted_bugs.py) breaks the engine in one way at a time and lets
only the simulator look for the problem:

| Planted bug | First scenario that exposes it |
|---|---|
| Confirm a put without syncing the log | `replay store 1` |
| Confirm a remove without syncing the log | `replay store 2 1p 6p` |
| Never sync the folder after creating the file | `replay log 0` |
| Ignore checksums during recovery | `replay log 0 6p 5p` |
| Leave the length out of the checksum | `replay log 0 6p 5p` |
| Leave damaged records in place after recovery | `replay log 1 7p 3k` |
| Do not sync at the end of recovery | `replay log 0 1p 5p` |
| Sync before removing damaged records, not after | `replay log 1 7p 5p` |
| Refuse to open a log whose creation was interrupted | `replay log 0 1k 2p` |
| Tree: confirm a transaction without syncing the log | `replay tree 0 1p 3p` |
| Tree: confirm a transaction without saving the ones it has read from | `replay tree 4 1p 8p` |
| Tree: write a page to the main file before its commit is synced | `replay tree 1 6k 12p` |
| Tree: sync only the commits before that one | `replay tree 1 6k 12p` |
| Tree: start counting log positions again after a checkpoint | `replay tree 0 1p 6k` |
| Tree: clear the log before the main file is synced | `replay tree 0 1p 9p` |
| Tree: do not sync after clearing the log | `replay tree 0 6p 6k` |
| Tree: during recovery, write pages before the log is synced | `replay tree 0 6k 2p` |
| Tree: create the main file after syncing the folder | `replay tree 0 1p 10p` |
| Tree: write uncommitted pages to the main file | `replay tree 0 1p 6k` |
| Tree: leave page 0 out of the log | `replay tree 0` |
| Tree: forget pages in memory during a checkpoint | `replay tree 1` |
| Tree: undo a transaction with an outdated page | `replay tree 2 8p 10p` |

The interrupted log creation was a real bug. The first search found it in code that passed all 36 tests
written before the simulator:

```text
run 2
  1. create log
  2. sync directory
  3. write log at 0, 8 bytes
  4. sync log   <-- CRASH
power lost
  unsynced write at 0: only its bytes 6 to 6 survived
run 3
  1. sync directory

FAILED: the engine stopped with an error: not a BlackoutDB log
```

The file had grown to its new size, but held garbage where the header should have been. The engine
took it for someone else's file and would have refused to open it forever.

### What it does not prove

- It covers the failures it models: lost, torn and reordered writes, and lost file names. It does not
  model synced data going bad later, or a sync that reports an error.
- If a drive reports a sync as finished when it is not, data can be lost. One of the tests confirms
  that the search notices this.
- The simulated disk replaces the code that calls Linux, so that code has only ordinary tests.
- It runs one thread, so that every crash can be repeated exactly. It does cover commits that are still
  waiting for their sync, and pages that are evicted in the meantime. Locking is tested separately, with
  real threads and ThreadSanitizer.
- It is a search over many small workloads, not a proof.

## How the engine works

### The log-based store

[`Store`](src/store.h) keeps every value in memory and appends each change to a [`Log`](src/log.h).
`put` returns only after the change is synced. Opening the store replays the log, stops at the first
incomplete or damaged record, and removes everything from there on.

Current limits:

- All data must fit in memory, and the log never shrinks.
- One process, one thread, one change at a time.
- If a record in the middle of the log is damaged, the intact records after it are discarded too. The
  store reports how many bytes it discarded, but it cannot tell damage from an interrupted write.

### The B+ tree

[`BTree`](src/btree.h) is a sorted map kept in 4 KB pages, for data larger than memory. Changes are made
in transactions:

```cpp
BTree::Transaction transaction = tree.begin();
transaction.put("alice", "90");
transaction.put("bob", "110");
transaction.commit();  // When this returns, both changes are safe. Without it, neither happens.
```

- [Pages](src/node.h) hold entries of any size up to 1,000 bytes. A sorted list of small slots points to
  the entries, so a page can be searched with binary search.
- Full pages split. Pages less than half full merge with a neighbor if both fit in one page, and
  freed pages are used again.
- The [buffer pool](src/buffer_pool.h) keeps recently used pages in memory and evicts the least recently
  used one. Uncommitted changes stay in memory, so undoing them never touches the disk.

### How a transaction survives a power failure

[`PageFile`](src/page_file.h) keeps a main file and a log. A commit writes every changed page to the log
as a single record and syncs it. The record has one checksum, so after a crash it is either complete or
ignored. Two rules keep every committed page intact in at least one of the two files:

1. A page is written to the main file only after the log that contains it was synced.
2. The log is cleared only after the main file was synced.

### Several threads and group commit

Threads take turns: one at a time can read or have a transaction open. Almost all of the time of a commit
is spent waiting for the storage device, though, and during that wait the tree is unlocked. Other
threads can commit in the meantime, and the next sync then saves all of their commits together.

This creates a new situation: a transaction can read and build on a commit that is not safe yet. Three
things keep that correct:

- The log is saved in order, so a later commit can never survive without the earlier ones.
- `commit()` waits for everything the transaction could have read, even if it changed nothing.
- If a sync fails, every waiting `commit()` throws, and the tree stops working until it is opened again.

`get` outside a transaction can return a value whose commit is still being saved.

### How fast is it?

Each transaction replaces one 100-byte value, and is safe on the storage device before it counts:

| Threads | Commits per second, one sync each | With group commit | Commits per sync | Slowest 1%, one sync each | Slowest 1%, group commit |
|---|---|---|---|---|---|
| 1 | 282 | 278 | 1 | 5 ms | 5 ms |
| 4 | 287 | 566 | 2 | 1,003 ms | 10 ms |
| 16 | 283 | 2,130 | 8 | 1,046 ms | 26 ms |
| 64 | 282 | 6,340 | 30 | 1,209 ms | 28 ms |

These are the medians of five runs of [`blackout_bench`](tools/blackout_bench.cpp), one second per
measurement, on 100,000 entries that fit in memory. The machine has an i7-12700K and ran Linux in WSL 2,
where one sync takes about 3.5 ms. A single thread has nobody to share a sync with, so it gains nothing.
Waits near 1,000 ms mean that some threads hardly got a turn: they are limited by the length of the test.

### Checkpoints

When the log grows past 4 MB, the next transaction starts with a checkpoint, which copies the pages to
the main file and clears the log. Opening the tree does the same with whatever the log contains.

Current limits:

- One process, and one transaction or read at a time. Reads do not run in parallel.
- A transaction can change at most about 4,000 pages, and they must fit in memory.
- Every commit writes whole pages, even for a small change.
- If a record in the middle of the log is damaged, that commit and all later ones in the log are lost.
  Because the main file may already contain newer pages, the tree can then be inconsistent.

The tests run 160,000 random operations in transactions, some of them undone, with as little as one page
of cache. They compare every tree with a `std::map` and regularly check all of its structural rules.

## Build and test

Requires Linux (or WSL). On Ubuntu 24.04:

```bash
sudo apt install build-essential clang cmake ninja-build libgtest-dev
scripts/test.sh            # builds and tests four configurations at the same time
scripts/planted_bugs.py    # checks that the simulator finds planted bugs
```

The four configurations are GCC and Clang with AddressSanitizer and UndefinedBehaviorSanitizer, Clang with
ThreadSanitizer, and an optimized GCC build. To run the search yourself, see one scenario step by step,
or measure the speed of the drive that holds a folder:

```bash
~/.cache/blackoutdb/release/blackout_sim 300
~/.cache/blackoutdb/release/blackout_sim replay log 1 7p 3k
~/.cache/blackoutdb/release/blackout_bench ~
```

`7p` cuts the power during operation 7 of the first run. `3k` then kills only the process during
operation 3 of the second run.

## Roadmap

- [x] File layer: positioned reads and writes, explicit sync, errors reported to the caller
- [x] Append-only log with checksums and recovery, and a small key-value store on top
- [x] Power-loss simulator, checked against deliberately introduced bugs
- [x] Pages, buffer pool and B+ tree
- [x] Transactions and checkpoints, making the B+ tree crash-safe
- [x] Group commit, thread safety and benchmarks
