#pragma once
#include <chrono>
#include <functional>
#include <future>

#include "zeta/framework/objects.hpp"
namespace zeta::framework::objects {
struct WireFrame {
  std::uint64_t id, seq, generation;
  std::string kind;
  Value payload;
};
struct Codec {
  std::function<std::string(const WireFrame&)> encode;
  std::function<WireFrame(std::string_view)> decode;
};
Codec json_codec();
struct BackpressureError : std::runtime_error {
  BackpressureError() : runtime_error("BACKPRESSURE") {}
};
struct PeerClosedError : std::runtime_error {
  PeerClosedError() : runtime_error("PEER_CLOSED") {}
};
struct Receipt {
  std::uint64_t id;
  bool ok;
  std::uint64_t generation;
};
struct LinkOptions {
  std::uint64_t generation = 0;
  std::size_t max_queue = 8;
  std::chrono::milliseconds ack_timeout{1000};
  Codec codec = json_codec();
  std::uint16_t port = 0;
};
struct Channel;
using Listener = std::function<void()>;
class Link {
 public:
  Link(std::shared_ptr<Channel>, int);
  bool closed() const;
  std::uint64_t generation() const;
  std::size_t queued() const;
  std::size_t pending_receipts() const;
  void send(Value);
  std::future<Receipt> send_with_receipt(
      Value, std::optional<std::chrono::milliseconds> timeout = {});
  Listener on_message(std::function<void(Value)>);
  Listener on_drain(Listener);
  Listener on_close(Listener);
  void pause();
  void resume();
  void ingest(std::string_view);
  void close();

 private:
  std::shared_ptr<Channel> channel_;
  int side_;
};
using LinkPair = std::pair<Link, Link>;
LinkPair memory_link_pair(LinkOptions = {});
LinkPair ipc_link_pair(LinkOptions = {});
LinkPair ws_link_pair(LinkOptions = {});
}  // namespace zeta::framework::objects
