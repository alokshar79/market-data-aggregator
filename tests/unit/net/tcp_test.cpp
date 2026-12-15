#include "mda/net/fd.hpp"
#include "mda/net/tcp.hpp"

#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#include <gtest/gtest.h>

#include "test_client.hpp"
#include "thread_helpers.hpp"

// The RAII descriptor and the TCP helpers (requirements §6.5.2), on loopback port 0.

namespace mda {
namespace {

bool is_open(int fd) {
  return ::fcntl(fd, F_GETFD) != -1; // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX API.
}

TEST(Fd, ClosesOnDestruction) {
  std::array<int, 2> pipe_fds{};
  ASSERT_EQ(::pipe(pipe_fds.data()), 0);
  const Fd write_end(pipe_fds[1]);
  {
    const Fd read_end(pipe_fds[0]);
    EXPECT_TRUE(is_open(pipe_fds[0]));
  }
  EXPECT_FALSE(is_open(pipe_fds[0]));
  EXPECT_EQ(errno, EBADF);
}

TEST(Fd, MoveLeavesSourceEmpty) {
  std::array<int, 2> pipe_fds{};
  ASSERT_EQ(::pipe(pipe_fds.data()), 0);
  const Fd write_end(pipe_fds[1]);
  Fd a(pipe_fds[0]);
  Fd b(std::move(a));
  EXPECT_FALSE(a); // NOLINT(bugprone-use-after-move): checking the moved-from state is the point.
  EXPECT_EQ(b.get(), pipe_fds[0]);
  Fd c;
  c = std::move(b);
  EXPECT_FALSE(b); // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(is_open(pipe_fds[0]));
  c.reset();
  EXPECT_FALSE(is_open(pipe_fds[0]));
  EXPECT_FALSE(c);
}

TEST(Tcp, ListenOnPortZeroGivesAPort) {
  const Fd listener = listen_tcp(0);
  EXPECT_TRUE(listener);
  EXPECT_NE(local_port(listener), 0);
}

TEST(Tcp, PortInUseThrows) {
  const Fd first = listen_tcp(0);
  EXPECT_THROW(listen_tcp(local_port(first)), std::system_error);
}

TEST(Tcp, AcceptWithNothingPendingIsEmpty) {
  const Fd listener = listen_tcp(0);
  EXPECT_FALSE(accept_client(listener)); // Non-blocking: returns at once.
}

TEST(Tcp, SendLineDeliversWholeLine) {
  const Fd listener = listen_tcp(0);
  test::TestClient client(local_port(listener));
  Fd server_side;
  // connect() has returned, so the connection is queued; accept is immediate in practice.
  ASSERT_TRUE(test::spin_until_for([&] { return bool(server_side = accept_client(listener)); }));
  EXPECT_TRUE(send_line(server_side, "hello\n"));
  EXPECT_EQ(client.read_line().value_or("<none>"), "hello");
}

TEST(Tcp, SendLineToClosedPeerReturnsFalseWithoutSigpipe) {
  const Fd listener = listen_tcp(0);
  test::TestClient client(local_port(listener));
  Fd server_side;
  ASSERT_TRUE(test::spin_until_for([&] { return bool(server_side = accept_client(listener)); }));
  client.close();
  // The first send after the peer closed may still succeed (the reset comes back with it);
  // a later one fails with EPIPE. Without MSG_NOSIGNAL, SIGPIPE would end the test process.
  EXPECT_TRUE(test::spin_until_for([&] { return !send_line(server_side, "x\n"); }));
}

} // namespace
} // namespace mda
