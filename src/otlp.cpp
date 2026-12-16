#include "telemetry_io.hpp"
#include "telemetry_internal.hpp"
#include "zeta/runtime/json.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <thread>
#include <iomanip>
#include <sstream>

namespace zeta::framework {
namespace {
using namespace std::chrono;

struct Endpoint {
  std::string authority, path;
  int port = 80;
};

std::optional<Endpoint> parse_endpoint(std::string_view url) {
  if (!url.starts_with("http://")) return {};
  url.remove_prefix(7);
  for (unsigned char c : url) if (c <= 32 || c == 127) return {};
  auto slash = url.find_first_of("/?#");
  auto authority = url.substr(0, slash);
  auto colon = authority.find(':');
  auto host = authority.substr(0, colon);
  if (host != "localhost" && host != "127.0.0.1") return {};
  Endpoint out{std::string(authority), "/"};
  if (colon != authority.npos) {
    auto port = authority.substr(colon + 1);
    auto result = std::from_chars(port.data(), port.data() + port.size(), out.port);
    if (result.ec != std::errc{} || result.ptr != port.data() + port.size() || out.port < 1 || out.port > 65535) return {};
  }
  if (slash != url.npos) {
    auto path = url.substr(slash);
    path = path.substr(0, path.find('#'));
    out.path = path.starts_with("/") ? std::string(path) : "/" + std::string(path);
  }
  return out;
}

std::string lower(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

double retry_after(std::string text) {
  text.erase(0, text.find_first_not_of(" \t"));
  text.erase(text.find_last_not_of(" \t\r") + 1);
  double seconds = 0;
  auto parsed = std::from_chars(text.data(), text.data() + text.size(), seconds, std::chars_format::fixed);
  if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(seconds * 1000))
    return std::max(0.0, seconds * 1000);
  std::tm date{};
  std::istringstream input(text);
  input.imbue(std::locale::classic());
  if (!(input >> std::get_time(&date, "%a, %d %b %Y %H:%M:%S GMT"))) return 0;
#ifdef _WIN32
  auto timestamp = _mkgmtime(&date);
#else
  auto timestamp = timegm(&date);
#endif
  return std::max(0.0, duration<double, std::milli>(system_clock::from_time_t(timestamp) - system_clock::now()).count());
}

void wait_ready(detail::Socket fd, bool writing, steady_clock::time_point deadline) {
  auto remaining = duration_cast<microseconds>(deadline - steady_clock::now()).count();
  if (remaining <= 0) throw std::runtime_error("TIMEOUT");
  timeval timeout{};
  timeout.tv_sec = static_cast<decltype(timeout.tv_sec)>(remaining / 1000000);
  timeout.tv_usec = static_cast<decltype(timeout.tv_usec)>(remaining % 1000000);
  fd_set set, errors;
  FD_ZERO(&set);
  FD_ZERO(&errors);
  FD_SET(fd, &set);
  FD_SET(fd, &errors);
  int ready = select(static_cast<int>(fd + 1), writing ? nullptr : &set, writing ? &set : nullptr, &errors, &timeout);
  if (!ready) throw std::runtime_error("TIMEOUT");
  if (ready < 0 || FD_ISSET(fd, &errors)) throw std::runtime_error("network failure");
}

std::string exchange_http(const Endpoint& target, const std::string& request, int timeout_ms) {
  auto deadline = steady_clock::now() + milliseconds(timeout_ms);
  detail::LocalSocket socket;
  auto fd = socket.fd;
#ifdef _WIN32
  u_long nonblocking = 1;
  if (ioctlsocket(fd, FIONBIO, &nonblocking)) throw std::runtime_error("socket setup failed");
#else
  if (fd >= FD_SETSIZE || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) throw std::runtime_error("socket setup failed");
#ifdef SO_NOSIGPIPE
  int enabled = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
#endif
  auto addr = detail::loopback(target.port);
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
#ifdef _WIN32
    if (WSAGetLastError() != WSAEWOULDBLOCK) throw std::runtime_error("connect failed");
#else
    if (errno != EINPROGRESS) throw std::runtime_error("connect failed");
#endif
    wait_ready(fd, true, deadline);
    int error = 0;
    detail::SocketLength len = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) || error)
      throw std::runtime_error("connect failed");
  }
  std::size_t offset = 0;
  while (offset < request.size()) {
    wait_ready(fd, true, deadline);
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    auto n = send(fd, request.data() + offset, static_cast<int>(std::min<std::size_t>(65536, request.size() - offset)), flags);
    if (n <= 0) throw std::runtime_error("send failed");
    offset += n;
  }
  std::string response;
  while (response.find("\r\n\r\n") == response.npos) {
    wait_ready(fd, false, deadline);
    char buffer[4096];
    auto n = recv(fd, buffer, sizeof(buffer), 0);
    if (n <= 0 || response.size() > 65536) throw std::runtime_error("invalid response");
    response.append(buffer, n);
  }
  return response;
}

ExportResult post(const OtlpWireOptions& options, const Value& payload, const std::string& code) {
  auto fail = [&](std::string error, bool retryable, int status = 0, double delay = 0) {
    ExportResult result{false, retryable, code + ": " + error, status, delay};
    try { if (options.on_failure) options.on_failure(result); } catch (...) {}
    return result;
  };
  auto target = parse_endpoint(options.endpoint);
  if (!target || options.timeout_ms <= 0) return fail("invalid loopback configuration", false);
  try {
    if (options.allow && !options.allow(options.endpoint)) return fail("EGRESS_DENIED", false);
    auto body = runtime::serialize_json(payload);
    if (!body.ok()) return fail("invalid JSON", false);
    std::string request = "POST " + target->path + " HTTP/1.1\r\nHost: " + target->authority + "\r\n";
    TelemetryAttributes headers{{"content-type", "application/json"}};
    for (const auto& [key, value] : options.headers) {
      auto name = lower(key);
      if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != name.npos ||
          name == "host" || name == "connection" || name == "content-length" || name == "transfer-encoding" ||
          value.find_first_of("\r\n") != value.npos || value.find('\0') != value.npos)
        return fail("invalid header", false);
      headers[name] = value;
    }
    for (const auto& [key, value] : headers) request += key + ": " + value + "\r\n";
    request += "Connection: close\r\nContent-Length: " + std::to_string(body.text->size()) + "\r\n\r\n" + *body.text;
    std::istringstream reply(exchange_http(*target, request, options.timeout_ms));
    std::string version, line;
    int status = 0;
    if (!(reply >> version >> status) || !version.starts_with("HTTP/") || status < 100 || status > 599)
      return fail("invalid response", true);
    if (status >= 200 && status < 300) return {};
    double delay = 0;
    std::getline(reply, line);
    while (std::getline(reply, line) && line != "\r") {
      if (lower(line).starts_with("retry-after:")) delay = retry_after(line.substr(12));
    }
    return fail(std::to_string(status), status == 429 || status >= 500, status, delay);
  } catch (const std::exception& ex) {
    return fail(ex.what(), true);
  } catch (...) {
    return fail("network failure", true);
  }
}

Value attributes(const TelemetryAttributes& fields) {
  Value::Array items;
  for (const auto& [key, text] : fields) {
    items.push_back(Value::object({{"key", Value::string(key)},
      {"value", Value::object({{"stringValue", Value::string(text)}})}}));
  }
  return Value::array(std::move(items));
}

Value envelope(const OtlpWireOptions& options, bool logs, Value::Array items) {
  auto resource = Value::object({{"attributes", attributes({{"service.name", options.service_name}})}});
  auto scope = Value::object({{"name", Value::string("zeta-agent")}});
  auto records = Value::object({{"scope", scope}, {logs ? "logRecords" : "spans", Value::array(std::move(items))}});
  auto bundle = Value::object({{"resource", resource}, {logs ? "scopeLogs" : "scopeSpans", Value::array({records})}});
  return Value::object({{logs ? "resourceLogs" : "resourceSpans", Value::array({bundle})}});
}

class AsyncLogSink final : public runtime::LogSink {
 public:
  AsyncLogSink(std::function<ExportResult(const runtime::LogRecord&)> exporter,
               std::shared_ptr<runtime::LogSink> file)
      : exporter_(std::move(exporter)), file_(std::move(file)), worker_([this] { drain(); }) {}
  ~AsyncLogSink() override {
    {
      std::lock_guard lock(mu_);
      stopped_ = true;
      changed_.notify_all();
    }
    worker_.join();
  }
  void emit(const runtime::LogRecord& record) override {
    std::lock_guard lock(mu_);
    queue_.push_back(record);
    changed_.notify_all();
  }
  void flush() {
    std::unique_lock lock(mu_);
    changed_.wait(lock, [&] { return queue_.empty(); });
  }

 private:
  void drain() {
    std::unique_lock lock(mu_);
    for (;;) {
      changed_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
      if (queue_.empty()) return;
      auto record = std::move(queue_.front());
      lock.unlock();
      bool delivered = false;
      try { delivered = exporter_(record).ok; } catch (...) {}
      if (!delivered && file_) {
        try { file_->emit(record); } catch (...) {}
      }
      lock.lock();
      queue_.pop_front();
      changed_.notify_all();
    }
  }
  std::function<ExportResult(const runtime::LogRecord&)> exporter_;
  std::shared_ptr<runtime::LogSink> file_;
  std::mutex mu_;
  std::condition_variable changed_;
  std::deque<runtime::LogRecord> queue_;
  bool stopped_ = false;
  std::thread worker_;
};
}  // namespace

ExportResult export_otlp_log(const OtlpWireOptions& options, const LogMessage& message) {
  std::string level = runtime::log_level_name(message.level);
  for (auto& c : level) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  auto severity = level == "ERROR" ? 17 : level == "WARN" ? 13 : 9;
  auto record = Value::object({
      {"timeUnixNano", Value::string(detail::nano_clock())},
      {"severityNumber", Value::i64(severity)}, {"severityText", Value::string(level)},
      {"body", Value::object({{"stringValue", Value::string(message.message)}})},
      {"attributes", attributes({{"fiber.uid", message.fiber_uid}, {"run.id", message.run_id}})}});
  return post(options, envelope(options, true, {record}), "OTLP_EXPORT_FAILED");
}

ExportResult export_otlp_span_batch(const OtlpWireOptions& options, const std::vector<Value>& spans) {
  if (spans.empty()) return {};
  Value::Array records;
  for (auto span : spans) {
    TelemetryAttributes fields;
    auto attrs = span.find("attributes");
    if (attrs && attrs->is_object()) {
      for (const auto& [key, value] : *attrs->as_object())
        if (value.is_string()) fields[key] = *value.as_string();
    }
    if (!span.is_object()) return {false, false, "invalid span"};
    span.set("attributes", attributes(fields));
    records.push_back(std::move(span));
  }
  return post(options, envelope(options, false, std::move(records)), "OTLP_SPAN_EXPORT_FAILED");
}

ExportResult export_otlp_spans(const OtlpWireOptions& options, const std::vector<OtlpSpan>& spans) {
  std::vector<Value> items;
  for (const auto& span : spans) items.push_back(span_value(span));
  return export_otlp_span_batch(options, items);
}

LogSinkResolution resolve_async_log_sink(std::function<ExportResult(const runtime::LogRecord&)> exporter,
                                         std::shared_ptr<runtime::LogSink> file) {
  auto sink = std::make_shared<AsyncLogSink>(std::move(exporter), std::move(file));
  return {"otlp", sink, [sink] { sink->flush(); }};
}

LogSinkResolution resolve_otlp_sink(OtlpWireOptions options, std::shared_ptr<runtime::LogSink> file) {
  if (!parse_endpoint(options.endpoint)) return {"file", std::move(file)};
  return resolve_async_log_sink([options = std::move(options)](const runtime::LogRecord& record) {
    auto field = [&](const char* key) {
      auto value = record.fields.find(key);
      return value && value->is_string() ? *value->as_string() : std::string{};
    };
    LogMessage message{field("$fiberUid"), field("$runId"), record.level, record.category, record.message, record.fields};
    return export_otlp_log(options, message);
  }, std::move(file));
}

}  // namespace zeta::framework
