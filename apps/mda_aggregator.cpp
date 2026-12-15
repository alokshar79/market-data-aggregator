// The market data aggregator process (requirements §6.6.2): parse the command line, block the
// shutdown signals, run the Application until SIGINT or SIGTERM, then print the final stats.
#include "mda/core/cli.hpp"
#include "mda/core/stats.hpp"
#include "mda/engine/application.hpp"

#include <csignal>
#include <exception>
#include <iostream>
#include <pthread.h>
#include <string_view>
#include <vector>

namespace {

constexpr int kExitBadCommandLine = 2; // DD-24 Q6
constexpr int kExitStartupFailure = 1;

} // namespace

int main(int argc, char* argv[]) {
  const std::vector<std::string_view> args(argv + 1, argv + argc);
  const mda::CliResult cli = mda::parse_args(args);
  if (cli.help) {
    std::cout << mda::usage();
    return 0;
  }
  if (!cli.config) {
    std::cerr << "mda_aggregator: " << cli.error << '\n' << mda::usage();
    return kExitBadCommandLine;
  }

  // Block SIGINT and SIGTERM before any thread exists: every thread inherits the mask, so the
  // signals stay pending until sigwait below takes them on this thread (§4). No handlers.
  sigset_t shutdown_signals;
  sigemptyset(&shutdown_signals);
  sigaddset(&shutdown_signals, SIGINT);
  sigaddset(&shutdown_signals, SIGTERM);
  if (const int rc = pthread_sigmask(SIG_BLOCK, &shutdown_signals, nullptr); rc != 0) {
    std::cerr << "mda_aggregator: pthread_sigmask failed: " << rc << '\n';
    return kExitStartupFailure;
  }

  try {
    mda::Application app(*cli.config);
    app.start();
    // The readiness line: after the mask and start(), so a signal from now on is a clean stop.
    std::cout << "listening on 127.0.0.1:" << app.port() << '\n' << std::flush;

    int signal = 0;
    if (const int rc = sigwait(&shutdown_signals, &signal); rc != 0) {
      std::cerr << "mda_aggregator: sigwait failed: " << rc << '\n';
      return kExitStartupFailure; // ~Application stops the threads in the §7 order.
    }
    std::cerr << "stopping on " << (signal == SIGINT ? "SIGINT" : "SIGTERM") << '\n';
    app.stop();
    std::cout << mda::format_stats(app.stats()) << std::flush;
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "mda_aggregator: " << e.what() << '\n';
    return kExitStartupFailure;
  }
}
