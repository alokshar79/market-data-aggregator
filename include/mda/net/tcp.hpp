#pragma once

#include "mda/net/fd.hpp"

#include <cstdint>
#include <string_view>

namespace mda {

/// Thin POSIX TCP helpers for the publisher (requirements §6.5.2). They know nothing about
/// quotes. Every socket they return is non-blocking.

/// A socket listening on 127.0.0.1:port (port 0 = any free port), with SO_REUSEADDR.
/// Throws std::system_error if the socket cannot be created, bound (e.g. the port is in use)
/// or put into the listening state.
Fd listen_tcp(std::uint16_t port);

/// The port a socket is bound to (tests listen on port 0). Throws std::system_error on failure.
std::uint16_t local_port(const Fd& socket);

/// Accepts one pending connection. Returns an empty Fd when none is pending (or the client
/// has already gone).
Fd accept_client(const Fd& listener);

/// One send(MSG_DONTWAIT | MSG_NOSIGNAL). True only if all of `line` was sent. False if the
/// send would block, was partial, or the peer has gone. Never raises SIGPIPE.
bool send_line(const Fd& socket, std::string_view line);

} // namespace mda
