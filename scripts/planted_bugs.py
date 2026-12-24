#!/usr/bin/env python3
"""Checks that the crash search can find bugs, by planting some.

Copies the project to a temporary folder once per bug, breaks one thing in the engine, and runs only
the crash search. Prints a table, and fails if any bug goes unnoticed.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SEEDS = "50"
COPIES = min(4, os.cpu_count() or 1)  # How many bugs to check at the same time.
# Divides the cores among the copies. If each build used all of them, memory could run out.
BUILD_JOBS = str(max(1, (os.cpu_count() or 1) // COPIES))
LOG, STORE = "src/log.cpp", "src/store.cpp"
PAGES, POOL, TREE = "src/page_file.cpp", "src/buffer_pool.cpp", "src/btree.cpp"
PUT_END = "  log_.append(record);\n  log_.sync();\n  apply(record);\n}"
REMOVE_END = "  log_.append(record);\n  log_.sync();\n  apply(record);\n  return true;"

# Description, then the edits to make: (file, old text, new text).
BUGS = [
    ("Confirm a put without syncing the log",
     [(STORE, PUT_END, PUT_END.replace("  log_.sync();\n", ""))]),
    ("Confirm a remove without syncing the log",
     [(STORE, REMOVE_END, REMOVE_END.replace("  log_.sync();\n", ""))]),
    ("Never sync the folder after creating the file",
     [(LOG, "  directory.sync();\n", "")]),
    ("Ignore checksums during recovery",
     [(LOG, "!= checksum) break;", "!= checksum) {}")]),
    ("Leave the length out of the checksum",
     [(LOG, "crc32c(std::span(record).subspan(kChecksumSize))",
       "crc32c(std::span(record).subspan(kRecordHeaderSize))"),
      (LOG, "crc32c(body)", "crc32c(payload)")]),
    ("Leave damaged records in place after recovery",
     [(LOG, "  if (discarded_bytes_ > 0) file_->truncate(end_);\n", "")]),
    ("Do not sync at the end of recovery",
     [(LOG, "  file_->sync();\n  synced_ =", "  synced_ =")]),
    ("Sync before removing damaged records, not after",
     [(LOG, "  if (discarded_bytes_ > 0) file_->truncate(end_);\n",
       "  file_->sync();\n  if (discarded_bytes_ > 0) file_->truncate(end_);\n"),
      (LOG, "  file_->sync();\n  synced_ =", "  synced_ =")]),
    ("Refuse to open a log whose creation was interrupted",
     [(LOG, "if (file_->size() > magic.size()) throw", "if (file_->size() > 0) throw")]),
    ("Tree: confirm a transaction without syncing the log",
     [(TREE, "tree.sync(commit_without_sync());", "commit_without_sync();")]),
    ("Tree: confirm a transaction without saving the ones it has read from",
     [(TREE, "  if (pool_.has_changes()) {", "  if (!pool_.has_changes()) {\n    in_transaction_ = false;\n"
       "    return 0;\n  } else {")]),
    ("Tree: write a page to the main file before its commit is synced",
     [(PAGES, "  log_.sync(log_position);\n", "")]),
    ("Tree: sync only the commits before that one",
     [(POOL, "  file_.commit(pages);\n", "  const auto before = file_.log_position();\n  file_.commit(pages);\n"),
      (POOL, ".log_position = file_.log_position();", ".log_position = before;")]),
    ("Tree: start counting log positions again after a checkpoint",
     [(LOG, "  cleared_ += end_ - kMagic.size();\n", "")]),
    ("Tree: clear the log before the main file is synced",
     [(PAGES, "  file_->sync();\n", "")]),
    ("Tree: do not sync after clearing the log",
     [(LOG, "  file_->sync();\n  failed_ = false;\n  cleared_", "  failed_ = false;\n  cleared_")]),
    ("Tree: during recovery, write pages before the log is synced",
     [(PAGES, ".assign(page.begin(), page.end());\n", ".assign(page.begin(), page.end());\n"
       "file_->write_at(position_of(read_u32(record.first<kIdSize>())), page);\n")]),
    ("Tree: create the main file after syncing the folder",
     [("src/page_file.h", "  std::unique_ptr<File> file_;\n  Log log_;\n",
       "  Log log_;\n  std::unique_ptr<File> file_;\n")]),
    ("Tree: write uncommitted pages to the main file",
     [(POOL, "  if (!empty_.empty()) return empty_.front();\n",
       "  for (const std::size_t f : changed_) file_.write(frames_[f].id, bytes(f), 0);\n"
       "  if (!empty_.empty()) return empty_.front();\n")]),
    ("Tree: leave page 0 out of the log",
     [(POOL, "for (const std::size_t frame : changed_) pages.emplace",
       "for (const std::size_t frame : changed_) if (frames_[frame].id != 0) pages.emplace")]),
    ("Tree: forget pages in memory during a checkpoint",
     [(POOL, "    if (frames_[frame].unwritten) write(frame);\n  }", "  }")]),
    ("Tree: undo a transaction with an outdated page",
     [(POOL, "    if (f.unwritten) {\n      std::swap", "    if (false) {\n      std::swap")]),
]


def check(bug):
    description, edits = bug
    with tempfile.TemporaryDirectory() as folder:
        copy = Path(folder) / "copy"
        shutil.copytree(ROOT, copy, ignore=shutil.ignore_patterns(".git"))
        for name, old, new in edits:
            path = copy / name
            text = path.read_text()
            if text.count(old) != 1:
                return description, "ERROR: the code to change was not found"
            path.write_text(text.replace(old, new))

        env = {**os.environ, "HOME": folder}
        for command in (
            ["cmake", "--preset", "release", "-DCMAKE_COMPILE_WARNING_AS_ERROR=OFF"],
            ["cmake", "--build", "--preset", "release", "--target", "blackout_sim",
             "--parallel", BUILD_JOBS],
        ):
            build = subprocess.run(command, cwd=copy, env=env, capture_output=True, text=True)
            if build.returncode != 0:
                return description, "ERROR: does not build\n" + build.stdout + build.stderr

        binary = Path(folder) / ".cache/blackoutdb/release/blackout_sim"
        try:
            search = subprocess.run([binary, SEEDS], capture_output=True, text=True, timeout=60)
        except subprocess.TimeoutExpired:
            return description, "ERROR: the search did not finish"
        found = re.search(r"blackout_sim (replay .*)", search.stdout)
        if search.returncode == 1 and found:
            return description, f"`{found[1]}`"
        return description, "NOT FOUND" if search.returncode == 0 else "ERROR: the search broke"


def main():
    with ThreadPoolExecutor(max_workers=COPIES) as pool:
        results = list(pool.map(check, BUGS))
    print("| Planted bug | First scenario that exposes it |\n|---|---|")
    for description, outcome in results:
        print(f"| {description} | {outcome} |")
    missed = sum(not outcome.startswith("`") for _, outcome in results)
    print(f"\nFound {len(results) - missed} of {len(results)}.")
    return 1 if missed else 0


if __name__ == "__main__":
    sys.exit(main())
