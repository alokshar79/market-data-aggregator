#include "mda/engine/publisher.hpp"

#include "mda/net/tcp.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>

namespace mda {

Publisher::Publisher(SpscRing<BestQuoteUpdate>& in, Stats& stats, std::uint16_t port)
    : in_(in)
    , stats_(stats)
    , listener_(listen_tcp(port))
    , port_(local_port(listener_)) {}

Publisher::~Publisher() {
  stop();
}

void Publisher::start() {
  if (started_) {
    throw std::logic_error("Publisher::start called twice");
  }
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void Publisher::stop() {
  if (!thread_.joinable()) {
    return;
  }
  stop_.store(true, std::memory_order_release);
  thread_.join();
}

void Publisher::run() {
  std::vector<pollfd> fds;
  for (;;) {
    fds.clear();
    fds.push_back({listener_.get(), POLLIN, 0});
    for (const Client& client : clients_) {
      fds.push_back({client.fd.get(), POLLIN, 0});
    }
    // A poll error (EINTR) only means this pass has no events; the loop goes on.
    const int ready = ::poll(fds.data(), fds.size(), static_cast<int>(kPollInterval.count()));
    if (ready > 0) {
      // fds[i + 1] belongs to clients_[i]: accept_new() below appends, so read clients first.
      for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (fds.at(i + 1).revents != 0 && !read_commands(clients_.at(i))) {
          clients_.at(i).dropped = true;
        }
      }
      if ((fds.front().revents & POLLIN) != 0) {
        accept_new();
      }
    }

    // §6.2.2: read closed() BEFORE the drain that must come back empty. The stop flag is read
    // first: in the §7 order close() happened before stop(), so seeing the flag means seeing
    // closed() too, and the loop drains until empty (Q1).
    const bool stop_requested = stop_.load(std::memory_order_acquire);
    const bool closed = in_.closed();
    const std::size_t drained = drain_ring();
    clients_.erase(
        std::remove_if(clients_.begin(), clients_.end(), [](const Client& c) { return c.dropped; }),
        clients_.end()); // Their sockets close here (RAII).
    if (closed ? drained == 0 : stop_requested) {
      break;
    }
  }
  clients_.clear(); // Every client socket closes, so clients see EOF.
}

void Publisher::accept_new() {
  for (;;) {
    Fd client = accept_client(listener_);
    if (!client) {
      return; // Nothing more pending.
    }
    clients_.push_back(Client{std::move(client), {}, {}, false});
    stats_.publication.clients.add();
  }
}

bool Publisher::read_commands(Client& client) {
  std::array<char, 4096> buffer{};
  const ssize_t got = ::recv(client.fd.get(), buffer.data(), buffer.size(), MSG_DONTWAIT);
  if (got == 0) {
    return false; // The client closed the connection.
  }
  if (got < 0) {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
  }
  client.input.append(buffer.data(), static_cast<std::size_t>(got));

  std::size_t start = 0;
  for (std::size_t end = client.input.find('\n'); end != std::string::npos;
       end = client.input.find('\n', start)) {
    const std::string_view line(client.input.data() + start, end - start);
    if (line.size() > kMaxCommandLength || !handle(client, parse_command(line))) {
      return false;
    }
    start = end + 1;
  }
  client.input.erase(0, start);                    // Keep the unfinished tail for the next recv.
  return client.input.size() <= kMaxCommandLength; // A longer line cannot be a command (Q2).
}

bool Publisher::handle(Client& client, const Command& command) {
  switch (command.kind) {
  case Command::Kind::kEmpty:
    return true;
  case Command::Kind::kBad:
    return send_line(client.fd, "ERR bad command\n");
  case Command::Kind::kSnapshot: {
    const auto it = latest_.find(command.instrument);
    if (it == latest_.end()) {
      return send_line(client.fd, "ERR unknown " + command.instrument + "\n");
    }
    return send_line(client.fd, it->second);
  }
  case Command::Kind::kSubscribe: {
    client.subscriptions.insert(command.instrument); // A set: subscribing twice is harmless.
    if (!send_line(client.fd, "OK SUBSCRIBE " + command.instrument + "\n")) {
      return false;
    }
    const auto it = latest_.find(command.instrument);
    return it == latest_.end() || send_line(client.fd, it->second); // The current image.
  }
  }
  return false;
}

std::size_t Publisher::drain_ring() {
  std::size_t count = 0;
  BestQuoteUpdate update;
  while (in_.try_pop(update)) {
    ++count;
    std::string& line = latest_[update.instrument];
    line = format_bbo(update);
    for (Client& client : clients_) {
      if (!client.dropped && client.subscriptions.count(update.instrument) != 0 &&
          !send_line(client.fd, line)) {
        client.dropped = true; // Slow, or gone: never waited for (FR-11, NFR-4).
        stats_.publication.slow_clients.add();
      }
    }
  }
  if (count != 0) {
    stats_.publication.received.add(count);
  }
  return count;
}

} // namespace mda
