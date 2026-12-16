#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <stdexcept>

namespace zeta::framework::detail {
#ifdef _WIN32
using Socket = SOCKET;
inline constexpr Socket invalid_socket = INVALID_SOCKET;
inline void close_socket(Socket fd) { closesocket(fd); }
inline void init_network() {
  static const int status = [] { WSADATA data; return WSAStartup(MAKEWORD(2, 2), &data); }();
  if (status != 0) throw std::runtime_error("network unavailable");
}
using SocketLength = int;
#else
using Socket = int;
using SocketLength = socklen_t;
inline constexpr Socket invalid_socket = -1;
inline void close_socket(Socket fd) { ::close(fd); }
inline void init_network() {}
#endif

struct LocalSocket {
  Socket fd;
  LocalSocket() {
    init_network();
    fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == invalid_socket) throw std::runtime_error("socket unavailable");
  }
  LocalSocket(const LocalSocket&) = delete;
  LocalSocket& operator=(const LocalSocket&) = delete;
  ~LocalSocket() { if (fd != invalid_socket) close_socket(fd); }
};

inline sockaddr_in loopback(int port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<unsigned short>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}
}  // namespace zeta::framework::detail
