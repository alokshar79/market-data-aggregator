#pragma once

#include "mda/core/validation.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace mda {

/// One generated feed line and the rule it is meant to break (requirements §6.4.1, DD-22 Q6).
struct GeneratedLine {
  std::string text;                           ///< One §5.1 feed line, without the '\n'.
  RejectReason expected = RejectReason::None; ///< None for a valid line.
};

/// A seeded stream of feed lines for one simulated source (requirements §6.4.1, DD-22).
///
/// No I/O and no threads: the same constructor arguments and the same `ts_ns` values give the
/// same lines on every platform (Q5). A valid line quotes a random instrument at its base price
/// plus or minus a random offset of up to 0.01%, with a spread of 0.03%, so books built from
/// several sources are never crossed (DD-29). With probability `crossed_pct`% a valid line
/// quotes away from the market instead (DD-30): its bid above every normal offer
/// (`cross_above`) or its offer below every normal bid, so the book is crossed while it is the
/// source's latest quote. With probability `invalid_ratio` the line is
/// instead one of eight fixed invalid lines, chosen at random (kInvalidLines in the .cpp).
class QuoteGenerator {
public:
  static constexpr std::size_t kInvalidCount = 8;
  /// The source id the spoofing invalid line uses (V-3). A generator cannot have this id.
  static constexpr const char* kSpoofSource = "SPOOF";

  /// Throws std::invalid_argument if `instruments` is empty, `invalid_ratio` is outside [0, 1],
  /// an id breaks V-2 (its valid lines would be rejected), `source` is kSpoofSource, or
  /// `crossed_pct` is above 100. With `crossed_pct` 0 (the default) no extra random number is
  /// drawn, so the stream is the same as without the option.
  QuoteGenerator(std::string source, std::vector<std::string> instruments, double invalid_ratio,
                 std::uint64_t seed, std::uint32_t crossed_pct = 0, bool cross_above = true);

  /// The next line, with timestamp `ts_ns` (the caller's clock). Throws std::invalid_argument
  /// if `ts_ns` <= 0, which would make a valid line break V-6.
  GeneratedLine next(std::int64_t ts_ns);

  /// Base price of instrument `index` (1.00, 1.25, 1.50, ...): valid prices stay within 0.01%.
  static double base_price(std::size_t index) noexcept;

private:
  double uniform() noexcept;                ///< In [0, 1), from the top 53 bits of the engine.
  std::size_t pick(std::size_t n) noexcept; ///< In [0, n).

  std::string source_;
  std::vector<std::string> instruments_;
  std::array<GeneratedLine, kInvalidCount> invalid_; ///< The invalid lines, with this source id.
  double invalid_ratio_;
  std::uint32_t crossed_pct_; ///< Chance in % that a valid line quotes away from the market.
  bool cross_above_;          ///< Away above (bid over every normal offer) or below.
  std::mt19937_64 engine_;
};

} // namespace mda
