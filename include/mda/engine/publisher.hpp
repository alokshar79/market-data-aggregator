#pragma once

#include "mda/core/protocol.hpp"
#include "mda/core/quote.hpp"
#include "mda/core/stats.hpp"
#include "mda/net/fd.hpp"
#include "mda/queue/spsc_ring.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mda {

/// The publisher thread (requirements §4, §6.5.3): serves the aggregated view to TCP clients
/// on 127.0.0.1 with `SNAPSHOT <instrument>` and `SUBSCRIBE <instrument>` (FR-9, FR-11, FR-16).
///
/// One poll loop accepts clients, reads their commands and drains the publish ring every 1 ms.
/// There are no output buffers: each line is sent at once with a non-blocking send, and a
/// client that cannot take a whole line is disconnected (FR-11, DD-23). The publisher therefore
/// never waits on a client, and the aggregator never waits on the publisher (NFR-4).
class Publisher {
public:
  static constexpr std::chrono::milliseconds kPollInterval{1};
  static constexpr std::size_t kMaxCommandLength = 64; ///< "SUBSCRIBE " plus a 32-char id fits.

  /// Opens the listening socket now, so a bad or busy port fails before any thread starts
  /// (FR-15): throws std::system_error. `in` and `stats` must outlive the publisher (§4).
  Publisher(SpscRing<BestQuoteUpdate>& in, Stats& stats, std::uint16_t port);
  ~Publisher(); ///< Calls stop().

  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  Publisher(Publisher&&) = delete;
  Publisher& operator=(Publisher&&) = delete;

  /// Starts the thread. Throws std::logic_error if it was already started.
  void start();

  /// Joins the thread. If the ring has been closed (the §7 order: the aggregator has stopped),
  /// the thread first sends every update left in it. If it never was, the thread ends at its
  /// next pass and the rest of the ring is not sent (Q1). Idempotent; no-op if never started.
  void stop();

  /// The port the publisher listens on (the real one when constructed with port 0).
  std::uint16_t port() const noexcept { return port_; }

private:
  struct Client {
    Fd fd;
    std::string input; ///< Bytes received that do not yet form a whole line.
    std::set<std::string> subscriptions;
    bool dropped = false;
  };

  void run();
  void accept_new();
  /// Reads what the client sent and answers every complete command. False: drop the client.
  bool read_commands(Client& client);
  bool handle(Client& client, const Command& command);
  /// Pops every update in the ring, caches it and sends it to its subscribers. Returns the count.
  std::size_t drain_ring();

  SpscRing<BestQuoteUpdate>& in_;
  Stats& stats_;
  Fd listener_;
  std::uint16_t port_;
  std::vector<Client> clients_; ///< Used only by the thread once started.
  /// Instrument -> its last BBO line (Q5). Used only by the thread once started.
  std::unordered_map<std::string, std::string> latest_;
  std::atomic<bool> stop_{false};
  bool started_ = false;
  std::thread thread_; ///< Last member: everything the thread uses is built before it.
};

} // namespace mda
