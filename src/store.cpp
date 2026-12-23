#include "store.h"

#include <stdexcept>
#include <utility>
#include <vector>

#include "encoding.h"

namespace blackout {
namespace {

//   put:     1  key length (4 bytes)  key  value
//   remove:  2  key
constexpr std::byte kPut{1};
constexpr std::byte kRemove{2};

std::string_view as_text(std::span<const std::byte> data) {
  return {reinterpret_cast<const char*>(data.data()), data.size()};
}

void append_text(std::vector<std::byte>& out, std::string_view text) {
  const auto data = std::as_bytes(std::span(text));
  out.insert(out.end(), data.begin(), data.end());
}

}  // namespace

Store::Store(std::unique_ptr<File> file)
    : log_(std::move(file), [this](std::span<const std::byte> record) { apply(record); }) {}

std::optional<std::string> Store::get(std::string_view key) const {
  const auto found = values_.find(key);
  if (found == values_.end()) return std::nullopt;
  return found->second;
}

void Store::put(std::string_view key, std::string_view value) {
  // Checked separately so that adding the sizes cannot overflow.
  if (key.size() > Log::kMaxPayload || value.size() > Log::kMaxPayload) {
    throw std::length_error("key or value is too large");
  }
  std::vector<std::byte> record{kPut};
  append_u32(record, static_cast<std::uint32_t>(key.size()));
  append_text(record, key);
  append_text(record, value);

  // Memory changes last, so get() never returns a value that a blackout could take back.
  log_.append(record);
  log_.sync();
  apply(record);
}

bool Store::remove(std::string_view key) {
  if (!values_.contains(key)) return false;
  std::vector<std::byte> record{kRemove};
  append_text(record, key);

  log_.append(record);
  log_.sync();
  apply(record);
  return true;
}

void Store::apply(std::span<const std::byte> record) {
  // The checksum already matched, so a record that makes no sense was written by a different
  // version or by a bug. Stop instead of guessing.
  if (record.empty()) throw std::runtime_error("empty record in log");
  const std::byte kind = record.front();
  const auto body = record.subspan(1);

  if (kind == kPut && body.size() >= 4) {
    const std::uint32_t key_size = read_u32(body.first<4>());
    const auto text = body.subspan(4);
    if (key_size <= text.size()) {
      values_.insert_or_assign(std::string(as_text(text.first(key_size))),
                               std::string(as_text(text.subspan(key_size))));
      return;
    }
  } else if (kind == kRemove) {
    const auto found = values_.find(as_text(body));
    if (found != values_.end()) values_.erase(found);
    return;
  }
  throw std::runtime_error("unreadable record in log");
}

}  // namespace blackout
