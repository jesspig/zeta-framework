#include "object_transport.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <random>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
namespace zeta::framework::objects {
namespace {
void require(bool ok) {
  if (!ok) throw std::runtime_error("LINK_TRANSPORT_FAILED");
}
struct Pipe {
#ifdef _WIN32
  HANDLE input = nullptr, output = nullptr;
  Pipe() { require(CreatePipe(&input, &output, nullptr, 4096)); }
  ~Pipe() {
    CloseHandle(input);
    CloseHandle(output);
  }
  int write_some(const char* data, int size) {
    DWORD n = 0;
    require(WriteFile(output, data, size, &n, nullptr));
    return n;
  }
  int read_some(char* data, int size) {
    DWORD n = 0;
    require(ReadFile(input, data, size, &n, nullptr));
    return n;
  }
#else
  int fds[2];
  Pipe() { require(::pipe(fds) == 0); }
  ~Pipe() {
    ::close(fds[0]);
    ::close(fds[1]);
  }
  int write_some(const char* data, int size) {
    return ::write(fds[1], data, size);
  }
  int read_some(char* data, int size) { return ::read(fds[0], data, size); }
#endif
};
struct Socket {
#ifdef _WIN32
  using Native = SOCKET;
  static constexpr Native invalid = INVALID_SOCKET;
  ~Socket() {
    if (fd != invalid) closesocket(fd);
  }
#else
  using Native = int;
  static constexpr Native invalid = -1;
  ~Socket() {
    if (fd != invalid) ::close(fd);
  }
#endif
  Native fd = invalid;
  void open() {
    fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd != invalid);
  }
  int write_some(const char* p, int n) { return ::send(fd, p, n, 0); }
  int read_some(char* p, int n) { return ::recv(fd, p, n, 0); }
};
template <class Out, class In>
std::string pass(Out& from, In& to, const std::string& raw) {
  std::string result(raw.size(), 0);
  std::size_t sent = 0, received = 0;
  while (sent < raw.size()) {
    int n = from.write_some(
        raw.data() + sent,
        static_cast<int>(std::min<std::size_t>(4096, raw.size() - sent)));
    require(n > 0);
    sent += n;
    while (received < sent) {
      int r = to.read_some(result.data() + received,
                           static_cast<int>(sent - received));
      require(r > 0);
      received += r;
    }
  }
  return result;
}
std::string base64(std::string_view bytes) {
  constexpr char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  unsigned buffer = 0, bits = 0;
  for (unsigned char c : bytes) {
    buffer = (buffer << 8) | c;
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      out += alphabet[(buffer >> bits) & 63];
    }
  }
  if (bits) out += alphabet[(buffer << (6 - bits)) & 63];
  while (out.size() % 4) out += "=";
  return out;
}
void append_be(std::string& s, std::uint64_t v, int n) {
  while (n) s += static_cast<char>(v >> (8 * --n));
}
std::string accept_key(std::string key) {
  key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  auto bits = key.size() * 8;
  key += char(128);
  while (key.size() % 64 != 56) key += char(0);
  append_be(key, bits, 8);
  std::array<std::uint32_t, 5> h = {0x67452301, 0xefcdab89, 0x98badcfe,
                                    0x10325476, 0xc3d2e1f0};
  for (std::size_t pos = 0; pos < key.size(); pos += 64) {
    std::uint32_t w[80] = {};
    for (int i = 0; i < 64; ++i)
      w[i / 4] = w[i / 4] * 256 + static_cast<unsigned char>(key[pos + i]);
    for (int i = 16; i < 80; ++i)
      w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    auto [a, b, c, d, e] = h;
    for (int i = 0; i < 80; ++i) {
      constexpr std::uint32_t k[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc,
                                     0xca62c1d6};
      auto f = i < 20              ? ((b & c) | (~b & d))
               : i >= 40 && i < 60 ? ((b & c) | (b & d) | (c & d))
                                   : (b ^ c ^ d);
      auto t = std::rotl(a, 5) + f + e + k[i / 20] + w[i];
      e = d;
      d = c;
      c = std::rotl(b, 30);
      b = a;
      a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::string digest;
  for (auto x : h) append_be(digest, x, 4);
  return base64(digest);
}
std::string random_bytes(int n) {
  std::random_device rng;
  std::string out;
  while (n--) out += static_cast<char>(rng());
  return out;
}
struct WebSocket {
  Socket sockets[2];
  explicit WebSocket(std::uint16_t port) {
#ifdef _WIN32
    struct Winsock {
      Winsock() {
        WSADATA data;
        require(WSAStartup(MAKEWORD(2, 2), &data) == 0);
      }
      ~Winsock() { WSACleanup(); }
    };
    static Winsock startup;
    using Length = int;
#else
    using Length = socklen_t;
#endif
    Socket server;
    server.open();
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    auto address = reinterpret_cast<sockaddr*>(&addr);
    Length len = sizeof(addr);
    require(::bind(server.fd, address, len) == 0 &&
            ::listen(server.fd, 1) == 0 &&
            ::getsockname(server.fd, address, &len) == 0);
    auto& client = sockets[1];
    auto& peer = sockets[0];
    client.open();
    require(::connect(client.fd, address, len) == 0);
    sockaddr_in source{}, remote{};
    require(::getsockname(client.fd, reinterpret_cast<sockaddr*>(&source),
                          &len) == 0);
    peer.fd = ::accept(server.fd, reinterpret_cast<sockaddr*>(&remote), &len);
    require(peer.fd != Socket::invalid && source.sin_port == remote.sin_port &&
            source.sin_addr.s_addr == remote.sin_addr.s_addr);
    auto key = base64(random_bytes(16));
    auto request =
        pass(client, peer,
             "GET / HTTP/1.1\r\nHost: localhost:" +
                 std::to_string(ntohs(addr.sin_port)) +
                 "\r\nUpgrade: websocket\r\nConnection: "
                 "Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                 key + "\r\n\r\n");
    auto offset = request.find("Sec-WebSocket-Key: ");
    require(offset != std::string::npos);
    auto accepted = accept_key(request.substr(offset + 19, 24));
    auto response =
        pass(peer, client,
             "HTTP/1.1 101 Switching Protocols\r\nUpgrade: "
             "websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                 accepted + "\r\n\r\n");
    require(response.find("Sec-WebSocket-Accept: " + accept_key(key)) !=
            std::string::npos);
  }
  std::string send(int side, const std::string& raw) {
    std::string frame(1, char(0x81));
    int extra = raw.size() < 126 ? 0 : raw.size() <= 65535 ? 2 : 8;
    frame += char((side ? 128 : 0) | (extra == 0   ? raw.size()
                                      : extra == 2 ? 126
                                                   : 127));
    append_be(frame, raw.size(), extra);
    auto mask = side ? random_bytes(4) : "";
    frame += mask;
    for (std::size_t i = 0; i < raw.size(); ++i)
      frame += side ? raw[i] ^ mask[i % 4] : raw[i];
    auto data = pass(sockets[side], sockets[1 - side], frame);
    require(data.size() >= 2 && static_cast<unsigned char>(data[0]) == 129 &&
            ((data[1] & 128) != 0) == bool(side));
    std::uint64_t size = data[1] & 127;
    std::size_t pos = 2;
    if (size >= 126) {
      int count = size == 126 ? 2 : 8;
      size = 0;
      while (count--)
        size = (size << 8) | static_cast<unsigned char>(data.at(pos++));
    }
    mask = data.substr(pos, side ? 4 : 0);
    pos += mask.size();
    require(pos <= data.size() && size == data.size() - pos);
    auto out = data.substr(pos);
    if (side)
      for (std::size_t i = 0; i < size; ++i) out[i] ^= mask[i % 4];
    return out;
  }
};
}  // namespace
Transport pipe_transport() {
  auto pipes = std::make_shared<std::array<Pipe, 2>>();
  return [pipes](int side, const std::string& raw) {
    auto& p = (*pipes)[side];
    return pass(p, p, raw);
  };
}
Transport websocket_transport(std::uint16_t port) {
  return [ws = std::make_shared<WebSocket>(port)](
             int side, const std::string& raw) { return ws->send(side, raw); };
}
}  // namespace zeta::framework::objects
