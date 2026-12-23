#include "sim_disk.h"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <utility>

namespace blackout::sim {

class SimFile final : public File {
 public:
  SimFile(SimDisk& disk, std::shared_ptr<SimDisk::Contents> contents)
      : disk_(disk), contents_(std::move(contents)), run_(disk.run_) {}

  std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const override {
    check_usable();
    const std::vector<std::byte>& data = contents_->current;
    if (offset >= data.size()) return 0;
    const auto source = std::span(data).subspan(offset);
    const std::size_t count = std::min(source.size(), out.size());
    std::ranges::copy(source.first(count), out.begin());
    return count;
  }

  void write_at(std::uint64_t offset, std::span<const std::byte> data) override {
    change({.offset = offset, .data = {data.begin(), data.end()}}, "write");
  }

  void truncate(std::uint64_t size) override {
    change({.is_truncate = true, .offset = size, .data = {}}, "truncate");
  }

  void sync() override {
    check_usable();
    // If the crash comes during a sync, it had not finished, so nothing is certain to be saved.
    if (disk_.begin_operation("sync " + contents_->name)) throw Crashed{};
    if (disk_.ignore_syncs_) return;
    contents_->durable = contents_->current;
    contents_->unsynced.clear();
  }

  std::uint64_t size() const override {
    check_usable();
    return contents_->current.size();
  }

 private:
  void check_usable() const {
    if (run_ != disk_.run_) throw std::logic_error("file used after a restart");
    if (disk_.crashed_) throw Crashed{};
  }

  void change(SimDisk::Change change, const char* kind) {
    check_usable();
    std::string description;
    if (disk_.tracing_) {
      description =
          std::string(kind) + " " + contents_->name + " at " + std::to_string(change.offset) +
          (change.is_truncate ? "" : ", " + std::to_string(change.data.size()) + " bytes");
    }
    const bool crash = disk_.begin_operation(description);
    SimDisk::apply(change, contents_->current);
    contents_->unsynced.push_back(std::move(change));
    if (crash) throw Crashed{};
  }

  SimDisk& disk_;
  std::shared_ptr<SimDisk::Contents> contents_;
  std::uint64_t run_;
};

std::unique_ptr<File> SimDisk::open(std::string_view name) {
  if (crashed_) throw Crashed{};
  auto found = files_.find(name);
  if (found == files_.end()) {
    const bool crash = begin_operation("create " + std::string(name));
    auto contents = std::make_shared<Contents>();
    contents->name = name;
    found = files_.emplace(name, std::move(contents)).first;
    if (crash) throw Crashed{};
  }
  return std::make_unique<SimFile>(*this, found->second);
}

void SimDisk::sync() {
  if (crashed_) throw Crashed{};
  if (begin_operation("sync directory")) throw Crashed{};
  if (ignore_syncs_) return;
  for (auto& [name, file] : files_) file->name_synced = true;
}

bool SimDisk::begin_operation(const std::string& description) {
  ++operations_;
  ++total_operations_;
  crashed_ = operations_ == crash_during_;
  if (tracing_) {
    note("  " + std::to_string(operations_) + ". " + description +
         (crashed_ ? "   <-- CRASH" : ""));
  }
  return crashed_;
}

void SimDisk::restart(CrashKind kind) {
  if (kind == CrashKind::kPowerLoss) {
    note("power lost");
    // Reseeding here makes the outcome depend on when the power failed, not only on the seed.
    random_.seed(seed_ * 1'000'003 + total_operations_);
    for (auto it = files_.begin(); it != files_.end();) {
      Contents& file = *it->second;
      if (!file.name_synced && random_below(2) == 0) {
        note("  " + file.name + " vanished: its name was never synced");
        it = files_.erase(it);
        continue;
      }
      lose_power(file);
      ++it;
    }
  } else {
    note("process killed");
  }
  ++run_;
  operations_ = 0;
  crash_during_ = 0;
  crashed_ = false;
}

void SimDisk::lose_power(Contents& file) {
  std::vector<std::byte> data = std::move(file.durable);
  for (const Change& change : file.unsynced) survive(change, data);
  file.current = data;
  file.durable = std::move(data);
  file.unsynced.clear();
  file.name_synced = true;
}

// Decides how much of one unsynced change reached the disk.
void SimDisk::survive(const Change& change, std::vector<std::byte>& data) {
  const std::string what = change.is_truncate ? "  unsynced truncate " : "  unsynced write ";
  const std::uint64_t outcome = random_below(change.is_truncate ? 2 : 3);
  if (outcome == 0) {
    note(what + "at " + std::to_string(change.offset) + ": lost");
    return;
  }
  if (outcome == 1) {
    note(what + "at " + std::to_string(change.offset) + ": survived");
    apply(change, data);
    return;
  }

  // Torn: only the bytes from `first` up to `last` arrived.
  const std::size_t first = random_below(change.data.size() + 1);
  const std::size_t last = first + random_below(change.data.size() - first + 1);
  note(what + "at " + std::to_string(change.offset) + ": only its bytes " + std::to_string(first) +
       " to " + std::to_string(last) + " survived");

  // The file may still have grown to its full new size. The missing part of the new space then
  // holds zeros or whatever the disk had there before.
  const std::size_t old_size = data.size();
  const std::size_t arrived = random_below(2) == 0 ? change.data.size() : last;
  if (change.offset + arrived > old_size) {
    data.resize(change.offset + arrived);
    if (random_below(2) == 0) {
      for (std::size_t i = old_size; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(random_below(256));
      }
    }
  }
  apply({.offset = change.offset + first,
         .data = {change.data.begin() + static_cast<std::ptrdiff_t>(first),
                  change.data.begin() + static_cast<std::ptrdiff_t>(last)}},
        data);
}

void SimDisk::apply(const Change& change, std::vector<std::byte>& data) {
  if (change.is_truncate) {
    data.resize(change.offset);
    return;
  }
  if (change.data.empty()) return;
  data.resize(std::max<std::size_t>(data.size(), change.offset + change.data.size()));
  std::ranges::copy(change.data, data.begin() + static_cast<std::ptrdiff_t>(change.offset));
}

void SimDisk::note(const std::string& line) {
  if (tracing_) trace_ += line + "\n";
}

}  // namespace blackout::sim
