// Process tests (requirements §6.6.4): run the built mda_aggregator binary, signal it, and check
// its exit code and output. MDA_AGGREGATOR_PATH is set by CMake.
#include "mda/net/fd.hpp"
#include "mda/net/tcp.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <fcntl.h>
#include <optional>
#include <ostream>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "test_client.hpp"

namespace mda {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::chrono::seconds kDeadline{20};

/// A pipe whose two ends are closed by RAII.
struct Pipe {
  Fd read;
  Fd write;
  Pipe() {
    std::array<int, 2> fds{};
    if (::pipe2(fds.data(), O_CLOEXEC) != 0) {
      throw std::runtime_error("pipe2 failed");
    }
    read = Fd(fds[0]);
    write = Fd(fds[1]);
  }
};

/// The mda_aggregator binary as a child process, with stdout and stderr captured. Every wait
/// has a deadline; the destructor kills and reaps a child that is still running.
class Child {
public:
  explicit Child(const std::vector<std::string>& args) {
    std::vector<std::string> argv_storage = {MDA_AGGREGATOR_PATH};
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (std::string& a : argv_storage) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, out_.write.get(), STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err_.write.get(), STDERR_FILENO);
    // The child starts with no signal blocked and SIGINT/SIGTERM at their defaults, whatever
    // the test runner's state: the binary must set up its own mask.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t none;
    sigemptyset(&none);
    sigset_t shutdown;
    sigemptyset(&shutdown);
    sigaddset(&shutdown, SIGINT);
    sigaddset(&shutdown, SIGTERM);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &shutdown);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    const int rc = ::posix_spawn(&pid_, argv[0], &actions, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
      throw std::runtime_error("posix_spawn failed");
    }
    out_.write.reset(); // Only the child writes; EOF comes when it exits.
    err_.write.reset();
  }

  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;
  Child(Child&&) = delete;
  Child& operator=(Child&&) = delete;

  ~Child() {
    if (!reaped_) {
      ::kill(pid_, SIGKILL);
      int status = 0;
      ::waitpid(pid_, &status, 0);
    }
  }

  /// The next stdout line, or std::nullopt on EOF or the deadline.
  std::optional<std::string> read_stdout_line() {
    for (;;) {
      const std::size_t end = stdout_.find('\n');
      if (end != std::string::npos) {
        std::string line = stdout_.substr(0, end);
        stdout_.erase(0, end + 1);
        return line;
      }
      if (!fill(out_.read, stdout_)) {
        return std::nullopt;
      }
    }
  }

  /// Reads stderr until it contains `text`. False on EOF or the deadline.
  bool wait_stderr(const std::string& text) {
    while (stderr_.find(text) == std::string::npos) {
      if (!fill(err_.read, stderr_)) {
        return false;
      }
    }
    return true;
  }

  void signal(int sig) const { ::kill(pid_, sig); }

  /// Waits for the exit and returns the exit code, or std::nullopt if the child did not exit
  /// normally (killed by a signal) or the deadline passed. Reads the rest of both pipes.
  std::optional<int> wait_exit() {
    while (fill(out_.read, stdout_)) {
    }
    while (fill(err_.read, stderr_)) {
    }
    const auto deadline = Clock::now() + kDeadline;
    int status = 0;
    while (::waitpid(pid_, &status, WNOHANG) == 0) {
      if (Clock::now() >= deadline) {
        return std::nullopt;
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(5)); // Polling only, not a timing guess.
    }
    reaped_ = true;
    if (!WIFEXITED(status)) {
      return std::nullopt;
    }
    return WEXITSTATUS(status);
  }

  const std::string& rest_of_stdout() const { return stdout_; }
  const std::string& all_stderr() const { return stderr_; }

private:
  /// Appends what arrives on `fd` before the deadline. False on EOF, error or the deadline.
  static bool fill(const Fd& fd, std::string& into) {
    pollfd p{fd.get(), POLLIN, 0};
    const int timeout_ms =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(kDeadline).count());
    if (::poll(&p, 1, timeout_ms) <= 0) {
      return false;
    }
    std::array<char, 4096> chunk{};
    const ssize_t n = ::read(fd.get(), chunk.data(), chunk.size());
    if (n <= 0) {
      return false;
    }
    into.append(chunk.data(), static_cast<std::size_t>(n));
    return true;
  }

  Pipe out_;
  Pipe err_;
  pid_t pid_ = 0;
  bool reaped_ = false;
  std::string stdout_;
  std::string stderr_;
};

/// "listening on 127.0.0.1:<port>" -> the port, or 0.
std::uint16_t port_from(const std::optional<std::string>& line) {
  const std::string prefix = "listening on 127.0.0.1:";
  if (!line || line->rfind(prefix, 0) != 0) {
    return 0;
  }
  return static_cast<std::uint16_t>(std::stoul(line->substr(prefix.size())));
}

// --- Clean shutdown on a signal (FR-13, FR-14) -------------------------------------------

/// The FR-13 printout is there: every counter name, one client, no slow client.
::testing::AssertionResult prints_every_counter(const std::string& out) {
  for (const char* name :
       {"accepted ", "rejected.format ", "rejected.ids ", "rejected.source_mismatch ",
        "rejected.prices ", "rejected.crossed ", "rejected.timestamp ", "processed ",
        "out_of_order ", "emitted ", "published ", "conflated ", "clients 1\n", "slow_clients 0\n",
        "received "}) {
    if (out.find(name) == std::string::npos) {
      return ::testing::AssertionFailure() << "missing '" << name << "' in:\n" << out;
    }
  }
  return ::testing::AssertionSuccess();
}

/// The value printed after `name `, or std::nullopt.
std::optional<std::uint64_t> counter(const std::string& out, const std::string& name) {
  const std::size_t at = out.find(name + ' ');
  if (at != 0 && (at == std::string::npos || out[at - 1] != '\n')) {
    return std::nullopt;
  }
  return std::stoull(out.substr(at + name.size() + 1));
}

/// The printout was taken after the §7 shutdown: nothing accepted is left unprocessed, nothing
/// published is left unsent, and every emitted update was published or conflated (FR-14).
::testing::AssertionResult counters_balance(const std::string& out) {
  const auto accepted = counter(out, "accepted");
  const auto processed = counter(out, "processed");
  const auto emitted = counter(out, "emitted");
  const auto published = counter(out, "published");
  const auto conflated = counter(out, "conflated");
  const auto received = counter(out, "received");
  if (!accepted || !processed || !emitted || !published || !conflated || !received) {
    return ::testing::AssertionFailure() << "a counter is missing in:\n" << out;
  }
  if (*accepted == 0 || *processed != *accepted || *received != *published ||
      *emitted != *published + *conflated) {
    return ::testing::AssertionFailure() << "counters do not balance:\n" << out;
  }
  return ::testing::AssertionSuccess();
}

struct SignalCase {
  std::string name;
  int signal;
  std::vector<std::string> extra_args;
  std::string command; ///< Sent once before the signal; its reply proves the pipeline is up.
};

std::ostream& operator<<(std::ostream& os, const SignalCase& c) {
  return os << c.name;
}

/// The reply to the row's command: `OK SUBSCRIBE X`, or a BBO / `ERR unknown` for a SNAPSHOT
/// (whether GBPUSD has been seen yet depends on timing; either reply proves the publisher runs).
bool is_reply(const std::string& command, const std::string& line) {
  if (command.rfind("SUBSCRIBE ", 0) == 0) {
    return line == "OK " + command;
  }
  return line.rfind("BBO,", 0) == 0 || line.rfind("ERR unknown ", 0) == 0;
}

class Signals : public ::testing::TestWithParam<SignalCase> {};

TEST_P(Signals, ExitsZeroAndPrintsStats) {
  const SignalCase& c = GetParam();
  std::vector<std::string> args = {"--sources",     "SRC_A,SRC_B", "--instruments",
                                   "EURUSD,GBPUSD", "--listen",    "0"};
  args.insert(args.end(), c.extra_args.begin(), c.extra_args.end());
  Child child(args);
  // The readiness line is printed after the mask and start(): signalling now is safe.
  const std::uint16_t port = port_from(child.read_stdout_line());
  ASSERT_NE(port, 0) << "no readiness line; stderr: " << child.all_stderr();

  test::TestClient client(port);
  ASSERT_TRUE(client.send(c.command + "\n"));
  ASSERT_TRUE(is_reply(c.command, client.read_line().value_or("")));

  child.signal(c.signal);
  EXPECT_EQ(child.wait_exit(), std::optional<int>(0)) << child.all_stderr();
  EXPECT_TRUE(prints_every_counter(child.rest_of_stdout()));
  EXPECT_TRUE(counters_balance(child.rest_of_stdout()));
  EXPECT_TRUE(client.wait_closed()); // The publisher closed its clients on the way out.
}

INSTANTIATE_TEST_SUITE_P(
    Rows, Signals,
    ::testing::Values(SignalCase{"Sigint", SIGINT, {"--rate", "1000"}, "SUBSCRIBE EURUSD"},
                      SignalCase{"Sigterm", SIGTERM, {"--rate", "1000"}, "SUBSCRIBE EURUSD"},
                      // Unpaced with both queues of size 1: at the signal, quotes are in flight
                      // and updates are pending, so stats read before the §7 shutdown would not
                      // balance.
                      SignalCase{"SigintUnderLoad",
                                 SIGINT,
                                 {"--ingest-capacity", "1", "--publish-capacity", "1"},
                                 "SNAPSHOT GBPUSD"}),
    [](const auto& info) { return info.param.name; });

// A second signal while the first shutdown runs stays blocked and is ignored (§6.6.2). With
// --rate 1 each feed handler sleeps 1 s per line, so the shutdown lasts up to 1 s and the second
// signal arrives while the worker threads still exist: if any of them had the signal unblocked,
// the default action would kill the process.
TEST(Process, SecondSignalDuringShutdownIsIgnored) {
  Child child(
      {"--sources", "SRC_A,SRC_B", "--instruments", "EURUSD", "--listen", "0", "--rate", "1"});
  ASSERT_NE(port_from(child.read_stdout_line()), 0) << child.all_stderr();
  child.signal(SIGINT);
  ASSERT_TRUE(child.wait_stderr("stopping on SIGINT")) << child.all_stderr();
  child.signal(SIGINT);
  EXPECT_EQ(child.wait_exit(), std::optional<int>(0)) << child.all_stderr();
  EXPECT_TRUE(counters_balance(child.rest_of_stdout()));
}

// --- Failing fast (FR-15) ----------------------------------------------------------------

struct BadCase {
  std::string name;
  std::vector<std::string> args;
  std::string message; ///< Expected in stderr.
};

std::ostream& operator<<(std::ostream& os, const BadCase& c) {
  return os << c.name;
}

class BadCommandLine : public ::testing::TestWithParam<BadCase> {};

TEST_P(BadCommandLine, ExitsTwoWithMessageAndUsage) {
  Child child(GetParam().args);
  EXPECT_EQ(child.wait_exit(), std::optional<int>(2));
  EXPECT_NE(child.all_stderr().find(GetParam().message), std::string::npos) << child.all_stderr();
  EXPECT_NE(child.all_stderr().find("usage:"), std::string::npos);
  EXPECT_EQ(child.rest_of_stdout(), "");
}

INSTANTIATE_TEST_SUITE_P(
    Rows, BadCommandLine,
    ::testing::Values(BadCase{"NoSources", {"--instruments", "EURUSD"}, "--sources: required"},
                      BadCase{"UnknownOption",
                              {"--sources", "A", "--instruments", "X", "--bogus", "1"},
                              "--bogus: unknown option"},
                      BadCase{"BadPort",
                              {"--sources", "A", "--instruments", "X", "--listen", "99999"},
                              "--listen: not a port"}),
    [](const auto& info) { return info.param.name; });

TEST(Process, HelpExitsZero) {
  Child child({"--help"});
  EXPECT_EQ(child.wait_exit(), std::optional<int>(0));
  EXPECT_NE(child.rest_of_stdout().find("usage:"), std::string::npos);
}

TEST(Process, BusyPortExitsOne) {
  const Fd holder = listen_tcp(0);
  const std::string port = std::to_string(local_port(holder));
  Child child({"--sources", "A", "--instruments", "X", "--listen", port});
  EXPECT_EQ(child.wait_exit(), std::optional<int>(1));
  EXPECT_NE(child.all_stderr().find("mda_aggregator: "), std::string::npos);
  EXPECT_EQ(child.rest_of_stdout(), ""); // Failed before the readiness line.
}

TEST(Process, UnwritableBookLogExitsOne) {
  Child child({"--sources", "A", "--instruments", "X", "--listen", "0", "--book-log",
               "/nonexistent-dir/book.log"});
  EXPECT_EQ(child.wait_exit(), std::optional<int>(1));
  EXPECT_NE(child.all_stderr().find("book log"), std::string::npos) << child.all_stderr();
}

TEST(Process, SpoofSourceExitsOne) {
  Child child({"--sources", "SPOOF", "--instruments", "X", "--listen", "0"});
  EXPECT_EQ(child.wait_exit(), std::optional<int>(1));
  EXPECT_NE(child.all_stderr().find("SPOOF"), std::string::npos) << child.all_stderr();
}

} // namespace
} // namespace mda
