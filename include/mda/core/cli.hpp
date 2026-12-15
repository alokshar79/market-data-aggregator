#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mda {

/// The application's configuration from the command line (requirements §10, §6.6.1).
struct AppConfig {
  std::vector<std::string> sources;     ///< --sources A,B,C (required)
  std::vector<std::string> instruments; ///< --instruments X,Y (required)
  double invalid_ratio = 0.01;          ///< --invalid-ratio, in [0, 1]
  std::uint32_t crossed_pct = 0;        ///< --crossed-pct, in [0, 100] (DD-30)
  std::uint64_t seed = 42;              ///< --seed; source i gets seed + i
  std::uint32_t rate = 0;               ///< --rate: lines per second per source, 0 = unpaced
  std::uint16_t port = 9000;            ///< --listen; 0 = any free port (DD-24 Q2)
  std::size_t ingest_capacity = 65536;  ///< --ingest-capacity, >= 1
  std::size_t publish_capacity = 16384; ///< --publish-capacity, a power of two
  std::uint64_t max_lines = 0;          ///< --max-lines per source, 0 = unlimited
  std::string book_log;                 ///< --book-log PATH; empty = no book log (DD-25)
};

/// What parse_args found: a config, a request for help, or an error message.
struct CliResult {
  std::optional<AppConfig> config; ///< Set on success.
  bool help = false;               ///< --help was given: print usage() and exit 0.
  std::string error;               ///< Set on failure; it names the option, e.g. "--listen: ...".
};

/// Parses and validates the command line, without argv[0] (FR-15, DD-24 Q4–Q5). Pure: no I/O.
///
/// Options are `--name value`, each at most once. Lists are comma-separated, with no empty or
/// duplicate items, and every id must pass V-2. Numbers must parse whole (std::from_chars).
CliResult parse_args(const std::vector<std::string_view>& args);

/// The usage text for --help and for errors.
std::string usage();

} // namespace mda
