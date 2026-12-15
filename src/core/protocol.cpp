#include "mda/core/protocol.hpp"

#include "mda/core/validation.hpp"

#include <array>
#include <charconv>
#include <system_error>

namespace mda {
namespace {

constexpr std::string_view kSnapshot = "SNAPSHOT ";
constexpr std::string_view kSubscribe = "SUBSCRIBE ";

bool starts_with(std::string_view text, std::string_view prefix) noexcept {
  return text.substr(0, prefix.size()) == prefix;
}

template <class T> void append_number(std::string& out, T value) {
  std::array<char, 32> buffer{}; // Enough for any double or 64-bit integer.
  const auto [end, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (ec == std::errc{}) {
    out.append(buffer.data(), end);
  }
}

} // namespace

Command parse_command(std::string_view line) {
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return {Command::Kind::kEmpty, {}};
  }
  Command::Kind kind = Command::Kind::kBad;
  std::string_view instrument;
  if (starts_with(line, kSnapshot)) {
    kind = Command::Kind::kSnapshot;
    instrument = line.substr(kSnapshot.size());
  } else if (starts_with(line, kSubscribe)) {
    kind = Command::Kind::kSubscribe;
    instrument = line.substr(kSubscribe.size());
  }
  if (kind == Command::Kind::kBad || !is_valid_id(instrument)) {
    return {Command::Kind::kBad, {}};
  }
  return {kind, std::string(instrument)};
}

std::string format_bbo(const BestQuoteUpdate& update) {
  std::string line = "BBO,";
  line.reserve(128);
  append_number(line, update.seq);
  line += ',';
  line += update.instrument;
  line += ',';
  append_number(line, update.bid);
  line += ',';
  line += update.bid_src;
  line += ',';
  append_number(line, update.offer);
  line += ',';
  line += update.offer_src;
  line += update.crossed ? ",1," : ",0,";
  append_number(line, update.ts_ns);
  line += '\n';
  return line;
}

} // namespace mda
