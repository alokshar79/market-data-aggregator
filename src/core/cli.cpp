#include "mda/core/cli.hpp"

#include "mda/core/parser.hpp"
#include "mda/core/validation.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <system_error>
#include <utility>

namespace mda {
namespace {

/// Parses the whole text as an unsigned integer (no sign, no spaces, no trailing characters).
template <typename T> std::optional<T> parse_unsigned(std::string_view text) noexcept {
  T value{};
  const char* const end = text.data() + text.size();
  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage): from_chars takes an end pointer.
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (text.empty() || ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

/// Stores the parsed number in `out`, or returns the error message.
template <typename T> std::string set_unsigned(std::string_view value, T& out, const char* what) {
  const std::optional<T> v = parse_unsigned<T>(value);
  if (!v) {
    return std::string("not ") + what + ": " + std::string(value);
  }
  out = *v;
  return {};
}

/// A comma-separated list of V-2 ids with no empty or duplicate items. Sets `error` on failure.
std::vector<std::string> parse_ids(std::string_view text, std::string& error) {
  std::vector<std::string> ids;
  std::set<std::string_view> seen;
  std::size_t start = 0;
  for (;;) {
    const std::size_t comma = text.find(',', start);
    const std::string_view id = text.substr(
        start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    if (!is_valid_id(id)) {
      error = "not a valid id: '" + std::string(id) + "'";
      return {};
    }
    if (!seen.insert(id).second) {
      error = "duplicate id: " + std::string(id);
      return {};
    }
    ids.emplace_back(id);
    if (comma == std::string_view::npos) {
      return ids;
    }
    start = comma + 1;
  }
}

std::string set_ratio(std::string_view value, double& out) {
  const std::optional<double> r = detail::parse_double(value);
  if (!r || std::isnan(*r) || *r < 0.0 || *r > 1.0) { // from_chars accepts "nan".
    return "not a ratio in [0, 1]: " + std::string(value);
  }
  out = *r;
  return {};
}

/// A whole percentage in [0, 100] (DD-30).
std::string set_pct(std::string_view value, std::uint32_t& out) {
  constexpr std::uint32_t kMaxPct = 100;
  const auto v = parse_unsigned<std::uint32_t>(value);
  if (!v || *v > kMaxPct) {
    return "not a percentage 0-100: " + std::string(value);
  }
  out = *v;
  return {};
}

/// A capacity >= 1; with `power_of_two`, also a power of two (the publish ring).
std::string set_capacity(std::string_view value, std::size_t& out, bool power_of_two) {
  const auto v = parse_unsigned<std::size_t>(value);
  if (!v || *v == 0) {
    return "not a capacity >= 1: " + std::string(value);
  }
  if (power_of_two && (*v & (*v - 1)) != 0) {
    return "not a power of two: " + std::string(value);
  }
  out = *v;
  return {};
}

std::string set_path(std::string_view value, std::string& out) {
  if (value.empty()) {
    return "empty path";
  }
  out = std::string(value);
  return {};
}

/// Applies one option's value to `config`. Returns an empty string or the error message.
std::string apply_option(std::string_view name, std::string_view value, AppConfig& config) {
  std::string error;
  if (name == "--sources") {
    config.sources = parse_ids(value, error);
  } else if (name == "--instruments") {
    config.instruments = parse_ids(value, error);
  } else if (name == "--invalid-ratio") {
    error = set_ratio(value, config.invalid_ratio);
  } else if (name == "--crossed-pct") {
    error = set_pct(value, config.crossed_pct);
  } else if (name == "--seed") {
    error = set_unsigned(value, config.seed, "a number");
  } else if (name == "--rate") {
    error = set_unsigned(value, config.rate, "a rate");
  } else if (name == "--listen") {
    error = set_unsigned(value, config.port, "a port (0-65535)");
  } else if (name == "--ingest-capacity") {
    error = set_capacity(value, config.ingest_capacity, false);
  } else if (name == "--publish-capacity") {
    error = set_capacity(value, config.publish_capacity, true);
  } else if (name == "--book-log") {
    error = set_path(value, config.book_log);
  } else if (name == "--max-lines") {
    error = set_unsigned(value, config.max_lines, "a number");
  } else {
    return "unknown option";
  }
  return error;
}

CliResult failure(std::string_view option, std::string_view message) {
  CliResult r;
  r.error = std::string(option) + ": " + std::string(message);
  return r;
}

} // namespace

CliResult parse_args(const std::vector<std::string_view>& args) {
  if (std::find(args.begin(), args.end(), "--help") != args.end()) {
    CliResult r;
    r.help = true;
    return r;
  }
  AppConfig config;
  std::set<std::string_view> given;
  for (std::size_t i = 0; i < args.size(); i += 2) {
    const std::string_view name = args[i];
    if (name.substr(0, 2) != "--") {
      return failure(name, "unexpected argument");
    }
    if (i + 1 == args.size()) {
      return failure(name, "missing value");
    }
    if (!given.insert(name).second) {
      return failure(name, "given more than once");
    }
    if (const std::string error = apply_option(name, args[i + 1], config); !error.empty()) {
      return failure(name, error);
    }
  }
  if (config.sources.empty()) {
    return failure("--sources", "required");
  }
  if (config.instruments.empty()) {
    return failure("--instruments", "required");
  }
  CliResult r;
  r.config = std::move(config);
  return r;
}

std::string usage() {
  return "usage: mda_aggregator --sources ID[,ID...] --instruments ID[,ID...]\n"
         "                      [--invalid-ratio 0.01] [--crossed-pct 0] [--seed 42]\n"
         "                      [--rate 0] [--listen 9000] [--ingest-capacity 65536]\n"
         "                      [--publish-capacity 16384] [--max-lines 0]\n"
         "                      [--book-log PATH]\n"
         "  --crossed-pct  chance in % (0-100) that a valid line quotes away from the market:\n"
         "                 the book is crossed while it is that source's latest quote\n"
         "  --rate         lines per second per source (0 = as fast as possible)\n"
         "  --listen       TCP port on 127.0.0.1 (0 = any free port)\n"
         "  --max-lines    lines per source, then that source stops (0 = no limit)\n"
         "  --book-log     write every source's bid/ask and the best after each quote to PATH\n"
         "                 (debug: slows the aggregator, use it with --rate)\n"
         "SIGINT or SIGTERM shuts down cleanly and prints the final stats.\n";
}

} // namespace mda
