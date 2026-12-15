#pragma once

#include "mda/net/fd.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>

namespace mda::test {

/// A blocking TCP client for the publisher tests (requirements §6.5.6). Every wait polls with a
/// deadline that fails the test instead of hanging it; the deadline never decides correctness.
class TestClient {
public:
  static constexpr std::chrono::seconds kDeadline{10};

  /// Connects to 127.0.0.1:port. `receive_buffer` > 0 sets SO_RCVBUF before connecting, so a
  /// client that never reads fills its buffers quickly (the slow-client test).
  explicit TestClient(std::uint16_t port, int receive_buffer = 0)
      : fd_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    if (!fd_) {
      throw std::runtime_error("socket failed");
    }
    if (receive_buffer > 0 && ::setsockopt(fd_.get(), SOL_SOCKET, SO_RCVBUF, &receive_buffer,
                                           sizeof receive_buffer) != 0) {
      throw std::runtime_error("setsockopt(SO_RCVBUF) failed");
    }
    // Each send goes out at once (no Nagle delay), so split commands arrive as separate segments.
    const int on = 1;
    if (::setsockopt(fd_.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) != 0) {
      throw std::runtime_error("setsockopt(TCP_NODELAY) failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the POSIX sockets API.
    if (::connect(fd_.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
      throw std::runtime_error("connect failed");
    }
  }

  /// Sends all of `text` (blocking).
  bool send(std::string_view text) {
    while (!text.empty()) {
      const ssize_t n = ::send(fd_.get(), text.data(), text.size(), MSG_NOSIGNAL);
      if (n <= 0) {
        return false;
      }
      text.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
  }

  /// The next line without its '\n'. std::nullopt on EOF, error or the deadline.
  std::optional<std::string> read_line() {
    const auto deadline = std::chrono::steady_clock::now() + kDeadline;
    for (;;) {
      const std::size_t end = buffer_.find('\n');
      if (end != std::string::npos) {
        std::string line = buffer_.substr(0, end);
        buffer_.erase(0, end + 1);
        return line;
      }
      if (!fill(deadline)) {
        return std::nullopt;
      }
    }
  }

  /// Reads and discards until the publisher closes the connection: true on EOF or reset,
  /// false if the deadline passed first.
  bool wait_closed() {
    const auto deadline = std::chrono::steady_clock::now() + kDeadline;
    while (fill(deadline)) {
      buffer_.clear();
    }
    return closed_;
  }

  void close() { fd_.reset(); }

  /// True once a read has seen the publisher close the connection (EOF or reset), so a caller
  /// can tell that from the deadline after read_line() returns std::nullopt.
  bool eof() const noexcept { return closed_; }

private:
  /// Appends what arrives before the deadline. False on EOF, error or the deadline.
  bool fill(std::chrono::steady_clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      return false;
    }
    pollfd p{fd_.get(), POLLIN, 0};
    if (::poll(&p, 1, static_cast<int>(left.count())) <= 0) {
      return false; // The deadline (or a poll error).
    }
    std::array<char, 65536> chunk{};
    const ssize_t n = ::recv(fd_.get(), chunk.data(), chunk.size(), 0);
    if (n <= 0) {
      closed_ = (n == 0 || errno == ECONNRESET);
      return false;
    }
    buffer_.append(chunk.data(), static_cast<std::size_t>(n));
    return true;
  }

  Fd fd_;
  std::string buffer_;
  bool closed_ = false;
};

} // namespace mda::test
