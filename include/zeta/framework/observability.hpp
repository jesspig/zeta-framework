#pragma once

// Observability facade (IF-05): the only logging/event path framework
// code uses. It wraps the runtime Logger behind an emit-only surface
// (level-filtered structured records to a pluggable sink) plus a
// name-based event fan-out. No framework code writes to stdout/stderr
// or to the runtime default logger directly; the default sink here is
// an in-memory recorder so tests and embedders can audit every record.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "zeta/framework/objects.hpp"
#include "zeta/runtime/log.hpp"

namespace zeta::framework {

class Observability {
 public:
  using EventHandler =
      std::function<void(const std::string& event, const Value& payload)>;

  Observability();

  void emit(runtime::LogLevel level, std::string category,
            std::string message, Value fields = Value::object({}));
  void trace(std::string category, std::string message,
             Value fields = Value::object({}));
  void debug(std::string category, std::string message,
             Value fields = Value::object({}));
  void info(std::string category, std::string message,
            Value fields = Value::object({}));
  void warn(std::string category, std::string message,
            Value fields = Value::object({}));
  void error(std::string category, std::string message,
             Value fields = Value::object({}));

  std::uint64_t subscribe(std::string event, EventHandler handler);
  bool unsubscribe(std::uint64_t token);
  // Fan-out to current subscribers, and one facade log record carrying
  // the payload as structured fields.
  void emit_event(std::string event, Value payload);

  void set_sink(std::shared_ptr<runtime::LogSink> sink);
  std::shared_ptr<runtime::MemorySink> memory_sink() const { return sink_; }
  void set_minimum_level(runtime::LogLevel level);
  runtime::LogLevel minimum_level() const;
  std::size_t log_count() const { return sink_ ? sink_->size() : 0; }
  std::vector<runtime::LogRecord> records() const {
    return sink_ ? sink_->records() : std::vector<runtime::LogRecord>{};
  }

 private:
  runtime::Logger logger_;
  std::shared_ptr<runtime::MemorySink> sink_;
  mutable std::mutex mu_;
  std::map<std::uint64_t, std::pair<std::string, EventHandler>> handlers_;
  std::uint64_t next_token_ = 1;
};

}  // namespace zeta::framework
