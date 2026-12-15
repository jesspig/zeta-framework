#include "zeta/framework/observability.hpp"

namespace zeta::framework {

Observability::Observability() : sink_(std::make_shared<runtime::MemorySink>()) {
  logger_.set_sink(sink_);
  logger_.set_minimum_level(runtime::LogLevel::Trace);
}

void Observability::emit(runtime::LogLevel level, std::string category,
                         std::string message, Value fields) {
  logger_.emit(level, std::move(category), std::move(message),
               std::move(fields));
}

void Observability::trace(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Trace, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::debug(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Debug, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::info(std::string category, std::string message,
                         Value fields) {
  emit(runtime::LogLevel::Info, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::warn(std::string category, std::string message,
                         Value fields) {
  emit(runtime::LogLevel::Warn, std::move(category), std::move(message),
       std::move(fields));
}

void Observability::error(std::string category, std::string message,
                          Value fields) {
  emit(runtime::LogLevel::Error, std::move(category), std::move(message),
       std::move(fields));
}

std::uint64_t Observability::subscribe(std::string event, EventHandler handler) {
  const std::lock_guard<std::mutex> lock(mu_);
  const std::uint64_t token = next_token_++;
  handlers_.emplace(token, std::make_pair(std::move(event), std::move(handler)));
  return token;
}

bool Observability::unsubscribe(std::uint64_t token) {
  const std::lock_guard<std::mutex> lock(mu_);
  return handlers_.erase(token) > 0;
}

void Observability::emit_event(std::string event, Value payload) {
  std::vector<EventHandler> current;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    for (const auto& kv : handlers_) {
      if (kv.second.first == event) current.push_back(kv.second.second);
    }
  }
  for (const auto& handler : current) {
    if (handler) handler(event, payload);
  }
  emit(runtime::LogLevel::Info, "event", event, payload);
}

void Observability::set_sink(std::shared_ptr<runtime::LogSink> sink) {
  logger_.set_sink(std::move(sink));
}

void Observability::set_minimum_level(runtime::LogLevel level) {
  logger_.set_minimum_level(level);
}

runtime::LogLevel Observability::minimum_level() const {
  return logger_.minimum_level();
}

}  // namespace zeta::framework
