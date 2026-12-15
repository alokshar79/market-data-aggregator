#include "mda/sim/quote_generator.hpp"

#include "mda/core/quote.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace mda {
namespace {

/// One fixed invalid line per entry. "{src}" is replaced by the generator's source id, so each
/// line breaks exactly the rule it is tagged with (V-2 is checked before V-3, V-3 before V-4).
struct InvalidSample {
  std::string_view text;
  RejectReason reason;
};

constexpr std::array<InvalidSample, QuoteGenerator::kInvalidCount> kInvalidLines{{
    {"{src},EURUSD,1.1,1.2", RejectReason::Format},           // V-1: a field is missing
    {"{src},EURUSD,abc,1.2,1", RejectReason::Format},         // V-1: not a number
    {"{src},EURUSD,1.1,1.2,1,extra", RejectReason::Format},   // V-1: too many fields
    {"{src},EUR/USD,1.1,1.2,1", RejectReason::Ids},           // V-2: bad id character
    {"SPOOF,EURUSD,1.1,1.2,1", RejectReason::SourceMismatch}, // V-3: another source's id
    {"{src},EURUSD,-1.1,1.2,1", RejectReason::Prices},        // V-4: negative bid
    {"{src},EURUSD,1.3,1.2,1", RejectReason::Crossed},        // V-5: bid above offer
    {"{src},EURUSD,1.1,1.2,0", RejectReason::Timestamp},      // V-6: timestamp 0
}};

constexpr std::string_view kSourcePlaceholder = "{src}";
// The spread is more than twice the largest offset, so one source's bid is never above another
// source's offer: the simulated books are not crossed across sources (DD-29).
constexpr double kMaxOffset = 0.0001; ///< Valid prices: base ± 0.01%.
constexpr double kSpread = 0.0003;    ///< Offer = bid + 0.03% of the base.
/// A crossing quote's centre is this far from the base (DD-30). Above: its bid is at least
/// base × 1.0005, over every normal offer (at most base × 1.0004). Below: its offer is at most
/// base × 0.9995, under every normal bid (at least base × 0.9999), so one of each also cross.
constexpr double kCrossShift = 0.0006;
constexpr std::uint32_t kMaxPct = 100;
constexpr int kPriceDecimals = 6;

void append_price(std::string& out, double value) {
  std::array<char, 64> buf{};
  const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value,
                                       std::chars_format::fixed, kPriceDecimals);
  if (ec != std::errc{}) {
    throw std::logic_error("QuoteGenerator: price does not fit the buffer");
  }
  out.append(buf.data(), end);
}

bool valid_id(const std::string& id) {
  // validate() owns the V-2 rule; ask it rather than copying the rule here.
  Quote probe;
  probe.source = id;
  probe.instrument = id;
  probe.bid = 1.0;
  probe.offer = 1.0;
  probe.ts_ns = 1;
  return validate(probe, id) == RejectReason::None;
}

} // namespace

QuoteGenerator::QuoteGenerator(std::string source, std::vector<std::string> instruments,
                               double invalid_ratio, std::uint64_t seed, std::uint32_t crossed_pct,
                               bool cross_above)
    : source_(std::move(source))
    , instruments_(std::move(instruments))
    , invalid_ratio_(invalid_ratio)
    , crossed_pct_(crossed_pct)
    , cross_above_(cross_above)
    , engine_(seed) {
  if (instruments_.empty()) {
    throw std::invalid_argument("QuoteGenerator: no instruments");
  }
  if (std::isnan(invalid_ratio_) || invalid_ratio_ < 0.0 || invalid_ratio_ > 1.0) {
    throw std::invalid_argument("QuoteGenerator: invalid_ratio must be in [0, 1]");
  }
  if (crossed_pct_ > kMaxPct) {
    throw std::invalid_argument("QuoteGenerator: crossed_pct must be in [0, 100]");
  }
  if (!valid_id(source_) || source_ == kSpoofSource) {
    throw std::invalid_argument("QuoteGenerator: bad source id '" + source_ + "'");
  }
  for (const std::string& instrument : instruments_) {
    if (!valid_id(instrument)) {
      throw std::invalid_argument("QuoteGenerator: bad instrument id '" + instrument + "'");
    }
  }
  for (std::size_t i = 0; i < kInvalidCount; ++i) {
    std::string text(kInvalidLines.at(i).text);
    if (text.compare(0, kSourcePlaceholder.size(), kSourcePlaceholder) == 0) {
      text.replace(0, kSourcePlaceholder.size(), source_);
    }
    invalid_.at(i) = GeneratedLine{std::move(text), kInvalidLines.at(i).reason};
  }
}

double QuoteGenerator::base_price(std::size_t index) noexcept {
  return 1.0 + (0.25 * static_cast<double>(index));
}

double QuoteGenerator::uniform() noexcept {
  // The engine's output is fixed by the standard; the std distributions are not (Q5).
  constexpr double kTwoToMinus53 = 1.0 / 9007199254740992.0;
  return static_cast<double>(engine_() >> 11U) * kTwoToMinus53;
}

std::size_t QuoteGenerator::pick(std::size_t n) noexcept {
  const auto i = static_cast<std::size_t>(uniform() * static_cast<double>(n));
  return std::min(i, n - 1);
}

GeneratedLine QuoteGenerator::next(std::int64_t ts_ns) {
  if (ts_ns <= 0) {
    throw std::invalid_argument("QuoteGenerator::next: ts_ns must be > 0");
  }
  if (uniform() < invalid_ratio_) {
    return invalid_.at(pick(kInvalidCount));
  }
  const std::size_t k = pick(instruments_.size());
  const double base = base_price(k);
  double centre = base;
  if (crossed_pct_ > 0 && uniform() * 100.0 < static_cast<double>(crossed_pct_)) {
    centre = cross_above_ ? base * (1.0 + kCrossShift) : base * (1.0 - kCrossShift - kSpread);
  }
  const double bid = centre + (base * kMaxOffset * ((2.0 * uniform()) - 1.0)); // ± 0.01%
  const double offer = bid + (base * kSpread);

  std::string line = source_;
  line.append(1, ',').append(instruments_[k]).append(1, ',');
  append_price(line, bid);
  line.append(1, ',');
  append_price(line, offer);
  line.append(1, ',').append(std::to_string(ts_ns));
  return {std::move(line), RejectReason::None};
}

} // namespace mda
