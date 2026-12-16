#include "telemetry_io.hpp"
#include "sha256.hpp"
#include "zeta/framework/observability.hpp"
#include "zeta/runtime/json.hpp"
#include <chrono>
#include <cstdio>
#include <fstream>
#include "telemetry_internal.hpp"
#include <thread>

namespace zeta::framework {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

using detail::random_hex;

std::string json_text(const Value& value) {
  auto json = runtime::serialize_json(value);
  if (!json.ok()) throw std::runtime_error("TELEMETRY_SERIALIZATION_FAILED");
  return std::move(*json.text);
}

std::string string_field(const Value& value, const char* key) {
  auto field = value.find(key);
  return field && field->is_string() ? *field->as_string() : "";
}

void durable_write(const fs::path& path, const std::string& data, bool append) {
  if (path.has_parent_path()) fs::create_directories(path.parent_path());
#ifdef _WIN32
  std::FILE* file = nullptr;
  _wfopen_s(&file, path.c_str(), append ? L"ab" : L"wbx");
#else
  auto file = std::fopen(path.c_str(), append ? "ab" : "wbx");
#endif
  if (!file) throw std::runtime_error("TELEMETRY_SPOOL_OPEN_FAILED");
  bool ok = std::fwrite(data.data(), 1, data.size(), file) == data.size() && std::fflush(file) == 0;
#ifdef _WIN32
  ok = ok && _commit(_fileno(file)) == 0;
#else
  ok = ok && fsync(fileno(file)) == 0;
#endif
  if (std::fclose(file) || !ok) throw std::runtime_error("TELEMETRY_SPOOL_WRITE_FAILED");
}

// Only a malformed, unterminated final record is recoverable.
void prepare_tail(const fs::path& path, bool append) {
  if (!fs::exists(path)) return;
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) throw std::runtime_error("TELEMETRY_SPOOL_READ_FAILED");
  std::streamoff size = stream.tellg(), pos = size;
  if (!size) return;
  std::string tail;
  while (pos > 0) {
    auto count = std::min<std::streamoff>(4096, pos);
    pos -= count;
    std::string part(static_cast<std::size_t>(count), 0);
    if (!stream.seekg(pos).read(part.data(), count)) throw std::runtime_error("TELEMETRY_SPOOL_READ_FAILED");
    auto newline = part.rfind('\n');
    tail.insert(0, part.substr(newline + 1));
    if (newline != part.npos) break;
  }
  stream.close();
  if (tail.empty()) return;
  if (!runtime::parse_json(tail).ok()) {
    fs::resize_file(path, size - tail.size());
    durable_write(path, {}, true);
  } else if (append) durable_write(path, "\n", true);
}

std::string record_line(const std::string& id, const Value* value = nullptr) {
  if (id.empty()) throw std::runtime_error("TELEMETRY_SPOOL_EMPTY_ID");
  auto record = Value::object({{"type", Value::string(value ? "enqueue" : "ack")},
                               {"id", Value::string(id)}});
  if (value) record.set("value", *value);
  return json_text(record) + "\n";
}

std::vector<SpoolEntry> pending_entries(const fs::path& path, std::size_t limit,
                                        const std::set<std::string>& exclude) {
  if (!limit || !fs::exists(path)) return {};
  prepare_tail(path, false);
  std::ifstream stream(path, std::ios::binary);
  if (!stream) throw std::runtime_error("TELEMETRY_SPOOL_READ_FAILED");
  std::map<std::string, std::size_t> positions;
  std::vector<SpoolEntry> entries;
  std::string line;
  std::size_t number = 0;
  while (std::getline(stream, line)) {
    ++number;
    if (line.find_first_not_of(" \t\r") == line.npos) continue;
    auto json = runtime::parse_json(line);
    if (json.ok()) {
      auto id = string_field(*json.value, "id");
      auto type = string_field(*json.value, "type");
      if (!id.empty() && type == "ack") {
        positions.erase(id);
        continue;
      }
      auto item = json.value->find("value");
      if (!id.empty() && type == "enqueue" && item) {
        auto [pos, fresh] = positions.emplace(id, entries.size());
        if (fresh) entries.push_back({id, *item});
        else entries[pos->second].value = *item;
        continue;
      }
    }
    throw std::runtime_error("TELEMETRY_SPOOL_CORRUPT_LINE: " + std::to_string(number));
  }
  if (stream.bad()) throw std::runtime_error("TELEMETRY_SPOOL_READ_FAILED");
  std::vector<SpoolEntry> out;
  for (std::size_t i = 0; i < entries.size() && out.size() < limit; ++i) {
    const auto& id = entries[i].id;
    if (positions.contains(id) && positions.at(id) == i && !exclude.contains(id))
      out.push_back(std::move(entries[i]));
  }
  return out;
}
}  // namespace

int telemetry_spool_lock_port(const fs::path& path) {
  auto key = fs::absolute(path).lexically_normal().make_preferred().u8string();
#ifdef _WIN32
  for (auto& c : key) if (c >= u8'A' && c <= u8'Z') c += 32;
#endif
  auto hash = detail::sha256_hex({reinterpret_cast<const char*>(key.data()), key.size()});
  return 20000 + std::stoi(hash.substr(0, 4), nullptr, 16) % 40000;
}

FileTelemetrySpool::FileTelemetrySpool(fs::path path, std::function<std::string()> create_id,
                                       int timeout_ms, int retry_ms)
    : path_(fs::absolute(path)), create_id_(std::move(create_id)),
      timeout_ms_(timeout_ms), retry_ms_(retry_ms) {
  if (timeout_ms < 0 || retry_ms <= 0) throw std::invalid_argument("invalid spool timing");
  if (!create_id_) create_id_ = [] { return random_hex(16); };
}

FileTelemetrySpool::~FileTelemetrySpool() { close(); }

void FileTelemetrySpool::acquire() {
  if (closed_) throw std::runtime_error("TELEMETRY_SPOOL_CLOSED");
  if (socket_) return;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
  auto port = telemetry_spool_lock_port(path_);
  int denied = 0;
  for (;;) {
    detail::LocalSocket socket;
    auto address = detail::loopback(port);
    if (::bind(socket.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
        ::listen(socket.fd, 1) == 0) {
      socket_ = socket.fd;
      socket.fd = detail::invalid_socket;
      return;
    }
#ifdef _WIN32
    auto code = WSAGetLastError();
    bool busy = code == WSAEADDRINUSE, forbidden = code == WSAEACCES;
#else
    bool busy = errno == EADDRINUSE, forbidden = errno == EACCES;
#endif
    if (forbidden && denied++ < 64) {
      port = 20000 + (port - 20000 + 97) % 40000;
      continue;
    }
    if (!busy || std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("TELEMETRY_SPOOL_LOCK_TIMEOUT");
    std::this_thread::sleep_for(std::chrono::milliseconds(retry_ms_));
  }
}

std::vector<SpoolEntry> FileTelemetrySpool::load(std::size_t limit, const std::set<std::string>& exclude) {
  std::lock_guard lock(mu_);
  acquire();
  return pending_entries(path_, limit, exclude);
}

SpoolEntry FileTelemetrySpool::enqueue(Value value) {
  std::lock_guard lock(mu_);
  acquire();
  auto id = create_id_();
  auto line = record_line(id, &value);
  prepare_tail(path_, true);
  durable_write(path_, line, true);
  return {id, std::move(value)};
}

void FileTelemetrySpool::ack(const std::string& id) {
  std::lock_guard lock(mu_);
  acquire();
  auto line = record_line(id);
  prepare_tail(path_, true);
  durable_write(path_, line, true);
}

void FileTelemetrySpool::compact() {
  std::lock_guard lock(mu_);
  acquire();
  std::string text;
  for (const auto& entry : pending_entries(path_, std::size_t(-1), {}))
    text += record_line(entry.id, &entry.value);
  auto temporary = path_;
  temporary += "." + random_hex(16) + ".tmp";
  durable_write(temporary, text, false);
  fs::rename(temporary, path_);
#ifndef _WIN32
  int fd = ::open(path_.parent_path().c_str(), O_RDONLY);
  if (fd < 0) throw std::runtime_error("TELEMETRY_SPOOL_OPEN_FAILED");
  auto status = fsync(fd);
  ::close(fd);
  if (status != 0) throw std::runtime_error("TELEMETRY_SPOOL_SYNC_FAILED");
#endif
}

void FileTelemetrySpool::close() {
  std::lock_guard lock(mu_);
  if (socket_) detail::close_socket(static_cast<detail::Socket>(*socket_));
  socket_.reset();
  closed_ = true;
}

}  // namespace zeta::framework
