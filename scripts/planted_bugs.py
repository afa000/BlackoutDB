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
LOG, STORE = "src/log.cpp", "src/store.cpp"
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
     [(LOG, "  file_->sync();\n}\n\nvoid Log::require_healthy", "}\n\nvoid Log::require_healthy")]),
    ("Sync before removing damaged records, not after",
     [(LOG, "  if (discarded_bytes_ > 0) file_->truncate(end_);\n",
       "  file_->sync();\n  if (discarded_bytes_ > 0) file_->truncate(end_);\n"),
      (LOG, "  file_->sync();\n}\n\nvoid Log::require_healthy", "}\n\nvoid Log::require_healthy")]),
    ("Refuse to open a log whose creation was interrupted",
     [(LOG, "if (file_->size() > magic.size()) throw", "if (file_->size() > 0) throw")]),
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
            ["cmake", "--build", "--preset", "release", "--target", "blackout_sim"],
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
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        results = list(pool.map(check, BUGS))
    print("| Planted bug | First scenario that exposes it |\n|---|---|")
    for description, outcome in results:
        print(f"| {description} | {outcome} |")
    missed = sum(not outcome.startswith("`") for _, outcome in results)
    print(f"\nFound {len(results) - missed} of {len(results)}.")
    return 1 if missed else 0


if __name__ == "__main__":
    sys.exit(main())
