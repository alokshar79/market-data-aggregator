#include "mda/core/quote_book.hpp"

#include <algorithm>
#include <cassert>
#include <utility>

namespace mda {
namespace {

/// Index of the best quote on one side. `better(a, b)` is true when a's price is strictly better
/// than b's. Starting from the current holder and replacing only on a strict improvement keeps
/// the holder on a tie; if the holder has moved away, the first source (in first-seen order) at
/// the new best price wins (DD-16).
template <class Better>
std::size_t select_best(const std::vector<Quote>& quotes, std::size_t holder, Better better) {
  std::size_t best = holder;
  for (std::size_t i = 0; i < quotes.size(); ++i) {
    if (better(quotes[i], quotes[best])) {
      best = i;
    }
  }
  return best;
}

} // namespace

QuoteBook::QuoteBook(std::string instrument)
    : instrument_(std::move(instrument)) {}

ApplyResult QuoteBook::apply(Quote quote) {
  assert(quote.instrument == instrument_);

  const auto it = std::find_if(quotes_.begin(), quotes_.end(),
                               [&](const Quote& q) { return q.source == quote.source; });
  if (it != quotes_.end() && quote.ts_ns < it->ts_ns) {
    return {ApplyStatus::OutOfOrder, std::nullopt}; // V-7; an equal timestamp replaces.
  }

  // Capture the old best before storing: the stored quote may be the current holder's.
  const bool first_quote = quotes_.empty();
  const std::size_t old_bid = best_bid_;
  const std::size_t old_offer = best_offer_;
  const double old_bid_price = first_quote ? 0.0 : quotes_[old_bid].bid;
  const double old_offer_price = first_quote ? 0.0 : quotes_[old_offer].offer;
  const std::int64_t ts_ns = quote.ts_ns;
  const std::int64_t recv_ns = quote.recv_ns;

  if (it == quotes_.end()) {
    quotes_.push_back(std::move(quote));
  } else {
    *it = std::move(quote);
  }

  best_bid_ =
      select_best(quotes_, best_bid_, [](const Quote& a, const Quote& b) { return a.bid > b.bid; });
  best_offer_ = select_best(quotes_, best_offer_,
                            [](const Quote& a, const Quote& b) { return a.offer < b.offer; });

  const Quote& bid = quotes_[best_bid_];
  const Quote& offer = quotes_[best_offer_];
  // Exact comparison is intended: prices are only compared, never computed (requirements §12).
  const bool changed = first_quote || best_bid_ != old_bid || best_offer_ != old_offer ||
                       bid.bid != old_bid_price || offer.offer != old_offer_price;
  if (!changed) {
    return {ApplyStatus::BestUnchanged, std::nullopt};
  }

  ++seq_;
  last_ts_ns_ = ts_ns;
  last_recv_ns_ = recv_ns;
  BestQuoteUpdate update = make_update();
  return {ApplyStatus::BestChanged, std::move(update)};
}

std::optional<BestQuoteUpdate> QuoteBook::current() const {
  if (seq_ == 0) {
    return std::nullopt;
  }
  return make_update();
}

BestQuoteUpdate QuoteBook::make_update() const {
  const Quote& bid = quotes_[best_bid_];
  const Quote& offer = quotes_[best_offer_];
  BestQuoteUpdate update;
  update.seq = seq_;
  update.instrument = instrument_;
  update.bid = bid.bid;
  update.bid_src = bid.source;
  update.offer = offer.offer;
  update.offer_src = offer.source;
  update.crossed = bid.bid > offer.offer;
  update.ts_ns = last_ts_ns_;
  update.recv_ns = last_recv_ns_;
  return update;
}

ApplyResult QuoteBooks::apply(Quote quote) {
  auto it = books_.find(quote.instrument);
  if (it == books_.end()) {
    it = books_.try_emplace(quote.instrument, quote.instrument).first;
  }
  return it->second.apply(std::move(quote));
}

const QuoteBook* QuoteBooks::find(const std::string& instrument) const {
  const auto it = books_.find(instrument);
  return it == books_.end() ? nullptr : &it->second;
}

} // namespace mda
