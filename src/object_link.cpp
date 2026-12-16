#include "zeta/framework/object_link.hpp"

#include <condition_variable>
#include <deque>
#include <thread>

#include "object_transport.hpp"
#include "zeta/runtime/json.hpp"
namespace zeta::framework::objects {
static std::uint64_t number(const Value& obj, const char* field) {
  auto v = obj.find(field);
  if (v && v->is_u64()) return *v->as_u64();
  if (v && v->is_i64() && *v->as_i64() >= 0) return *v->as_i64();
  throw std::runtime_error("INVALID_WIRE_FRAME");
}
Codec json_codec() {
  return {[](const WireFrame& f) {
            auto json = runtime::serialize_json(
                Value::object({{"id", Value::u64(f.id)},
                               {"seq", Value::u64(f.seq)},
                               {"generation", Value::u64(f.generation)},
                               {"kind", Value::string(f.kind)},
                               {"payload", f.payload}}));
            if (!json.ok()) throw std::runtime_error("INVALID_WIRE_FRAME");
            return *json.text;
          },
          [](std::string_view s) {
            auto parsed = runtime::parse_json(s);
            auto kind = parsed.ok() ? parsed.value->find("kind") : nullptr;
            if (!kind || !kind->as_string())
              throw std::runtime_error("INVALID_WIRE_FRAME");
            auto& k = *kind->as_string();
            if (k != "data" && k != "receipt" && k != "close")
              throw std::runtime_error("INVALID_WIRE_FRAME");
            auto& v = *parsed.value;
            auto p = v.find("payload");
            return WireFrame{number(v, "id"), number(v, "seq"),
                             number(v, "generation"), k, p ? *p : Value{}};
          }};
}
using Clock = std::chrono::steady_clock;
struct Pending {
  Clock::time_point until;
  std::promise<Receipt> result;
};
struct Endpoint {
  bool paused = false, closed = false;
  std::uint64_t seq = 0, listener_id = 0, message_id = 0;
  std::function<void(Value)> message;
  std::map<std::uint64_t, Listener> closes, drains;
  std::deque<WireFrame> queue;
  std::map<std::uint64_t, Pending> pending;
};
struct Channel {
  LinkOptions options;
  Transport transfer;
  Endpoint ends[2];
  std::recursive_mutex mutex;
  std::condition_variable_any changed;
  std::jthread worker;
  Channel(LinkOptions o, Transport t)
      : options(std::move(o)),
        transfer(std::move(t)),
        worker([this](std::stop_token stop) { run(stop); }) {}
  ~Channel() {
    worker.request_stop();
    {
      std::lock_guard l(mutex);
      changed.notify_all();
    }
  }
  void shutdown(int side) {
    auto& e = ends[side];
    if (e.closed) return;
    e.closed = true;
    e.message = {};
    e.queue.clear();
    for (auto& [_, p] : e.pending)
      p.result.set_exception(std::make_exception_ptr(PeerClosedError()));
    e.pending.clear();
    auto hooks = std::move(e.closes);
    for (auto& [_, fn] : hooks) fn();
    changed.notify_all();
  }
  void transmit(int side, WireFrame frame) {
    auto raw = options.codec.encode(frame);
    deliver(1 - side, transfer(side, raw));
  }
  void deliver(int side, std::string_view raw) {
    auto& e = ends[side];
    if (e.closed) return;
    try {
      auto f = options.codec.decode(raw);
      if (f.kind == "close") {
        shutdown(side);
        return;
      }
      if (f.kind == "receipt") {
        auto node = e.pending.extract(f.id);
        if (node)
          node.mapped().result.set_value(
              {f.id, f.payload != Value::boolean(false), f.generation});
        return;
      }
      if (f.kind != "data" || f.generation != options.generation) return;
      auto cb = e.message;
      if (cb) {
        try {
          cb(f.payload);
        } catch (...) { /* A listener failure still acknowledges delivery. */
        }
      }
      transmit(side, {f.id, f.seq, options.generation, "receipt",
                      Value::boolean(true)});
    } catch (...) { /* Ignore malformed input on this endpoint. */
    }
  }
  void run(std::stop_token stop) {
    std::unique_lock lock(mutex);
    while (!stop.stop_requested()) {
      auto until = Clock::time_point::max();
      bool did_work = false;
      for (int i : {0, 1}) {
        auto& e = ends[i];
        for (auto it = e.pending.begin(); it != e.pending.end();) {
          if (it->second.until <= Clock::now()) {
            it->second.result.set_exception(
                std::make_exception_ptr(std::runtime_error("RECEIPT_TIMEOUT")));
            it = e.pending.erase(it);
          } else {
            until = std::min(until, it->second.until);
            ++it;
          }
        }
        if (e.closed || e.paused || e.queue.empty()) continue;
        did_work = true;
        auto f = std::move(e.queue.front());
        e.queue.pop_front();
        try {
          transmit(i, std::move(f));
          if (!e.closed && !e.paused && e.queue.empty()) {
            auto hooks = e.drains;
            for (auto& [_, fn] : hooks) fn();
          }
        } catch (...) {
          shutdown(i);
          shutdown(1 - i);
        }
      }
      if (!did_work) {
        if (until == Clock::time_point::max())
          changed.wait(lock);
        else
          changed.wait_until(lock, until);
      }
    }
  }
  void enqueue(int side, Value value) {
    auto& e = ends[side];
    auto id = ++e.seq;
    if (e.queue.size() >= options.max_queue) throw BackpressureError();
    e.queue.push_back({id, id, options.generation, "data", std::move(value)});
    changed.notify_all();
  }
};
Link::Link(std::shared_ptr<Channel> c, int i)
    : channel_(std::move(c)), side_(i) {}
std::uint64_t Link::generation() const { return channel_->options.generation; }
bool Link::closed() const {
  std::lock_guard l(channel_->mutex);
  return channel_->ends[side_].closed;
}
std::size_t Link::queued() const {
  std::lock_guard l(channel_->mutex);
  return channel_->ends[side_].queue.size();
}
std::size_t Link::pending_receipts() const {
  std::lock_guard l(channel_->mutex);
  return channel_->ends[side_].pending.size();
}
void Link::pause() {
  std::lock_guard l(channel_->mutex);
  channel_->ends[side_].paused = true;
}
void Link::resume() {
  std::lock_guard l(channel_->mutex);
  channel_->ends[side_].paused = false;
  channel_->changed.notify_all();
}
void Link::ingest(std::string_view raw) {
  std::lock_guard l(channel_->mutex);
  channel_->deliver(side_, raw);
}
void Link::send(Value value) {
  std::lock_guard l(channel_->mutex);
  if (!closed()) channel_->enqueue(side_, std::move(value));
}
std::future<Receipt> Link::send_with_receipt(
    Value v, std::optional<std::chrono::milliseconds> timeout) {
  std::lock_guard l(channel_->mutex);
  auto& e = channel_->ends[side_];
  Pending p{Clock::now() + timeout.value_or(channel_->options.ack_timeout), {}};
  auto result = p.result.get_future();
  try {
    if (e.closed) throw PeerClosedError();
    channel_->enqueue(side_, std::move(v));
    e.pending.emplace(e.seq, std::move(p));
  } catch (...) {
    p.result.set_exception(std::current_exception());
  }
  return result;
}
Listener Link::on_message(std::function<void(Value)> cb) {
  std::lock_guard l(channel_->mutex);
  auto& e = channel_->ends[side_];
  if (e.closed) throw std::runtime_error("LINK_CLOSED");
  if (e.message) throw std::runtime_error("SINGLE_LISTENER");
  e.message = std::move(cb);
  return [w = std::weak_ptr(channel_), i = side_, id = ++e.message_id] {
    if (auto c = w.lock()) {
      std::lock_guard lock(c->mutex);
      if (c->ends[i].message_id == id) c->ends[i].message = {};
    }
  };
}
static Listener subscribe(std::shared_ptr<Channel> c, int i, bool close,
                          Listener fn) {
  std::lock_guard l(c->mutex);
  auto& e = c->ends[i];
  if (close && e.closed) {
    fn();
    return [] {};
  }
  auto id = ++e.listener_id;
  (close ? e.closes : e.drains)[id] = std::move(fn);
  return [w = std::weak_ptr(c), i, id, close] {
    if (auto channel = w.lock()) {
      std::lock_guard lock(channel->mutex);
      auto& end = channel->ends[i];
      (close ? end.closes : end.drains).erase(id);
    }
  };
}
Listener Link::on_close(Listener fn) {
  return subscribe(channel_, side_, true, std::move(fn));
}
Listener Link::on_drain(Listener fn) {
  return subscribe(channel_, side_, false, std::move(fn));
}
void Link::close() {
  std::lock_guard l(channel_->mutex);
  if (closed()) return;
  auto id = ++channel_->ends[side_].seq;
  try {
    channel_->transmit(side_, {id, id, generation(), "close", {}});
  } catch (...) {
  }
  channel_->shutdown(side_);
  channel_->shutdown(1 - side_);
  channel_->transfer = {};
}
static LinkPair pair(LinkOptions o, Transport t) {
  auto c = std::make_shared<Channel>(std::move(o), std::move(t));
  return {Link(c, 0), Link(c, 1)};
}
LinkPair memory_link_pair(LinkOptions o) {
  return pair(o, [](int, const std::string& raw) { return raw; });
}
LinkPair ipc_link_pair(LinkOptions o) { return pair(o, pipe_transport()); }
LinkPair ws_link_pair(LinkOptions o) {
  return pair(o, websocket_transport(o.port));
}
}  // namespace zeta::framework::objects
