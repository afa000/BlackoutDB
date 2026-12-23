#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "file.h"
#include "log.h"

namespace blackout {

// A key-value store. Every change is appended to a log, and the current values are kept in memory.
// Opening the store rebuilds them by replaying the log.
//
// Limits: all data must fit in memory, the log never shrinks, and only one Store may use a file at
// a time. Not safe to use from several threads at once.
class Store {
 public:
  // Opens or creates the store kept in the file `name`.
  Store(Directory& directory, std::string_view name);

  std::optional<std::string> get(std::string_view key) const;

  // When put() or remove() returns, the change is on the storage device. If it throws, the change
  // is not visible here, but it may still appear after the store is reopened.
  void put(std::string_view key, std::string_view value);

  // Returns false, and writes nothing, if the key does not exist.
  bool remove(std::string_view key);

  std::size_t size() const { return values_.size(); }
  std::uint64_t discarded_bytes() const { return log_.discarded_bytes(); }

 private:
  void apply(std::span<const std::byte> record);

  // Declared before log_ because opening the log fills it in.
  std::map<std::string, std::string, std::less<>> values_;
  Log log_;
};

}  // namespace blackout
