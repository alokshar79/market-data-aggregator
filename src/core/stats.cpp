#include "mda/core/stats.hpp"

#include <sstream>

namespace mda {

std::string format_stats(const Stats& stats) {
  std::ostringstream out;
  const auto line = [&out](std::string_view name, const Counter& c) {
    out << name << ' ' << c.get() << '\n';
  };
  line("accepted", stats.ingest.accepted);
  for (std::size_t i = 1; i < kRejectReasonCount; ++i) { // 0 is RejectReason::None.
    out << "rejected." << to_string(static_cast<RejectReason>(i)) << ' '
        << stats.ingest.rejected.at(i).get() << '\n';
  }
  line("processed", stats.aggregation.processed);
  line("out_of_order", stats.aggregation.out_of_order);
  line("emitted", stats.aggregation.emitted);
  line("published", stats.aggregation.published);
  line("conflated", stats.aggregation.conflated);
  line("clients", stats.publication.clients);
  line("slow_clients", stats.publication.slow_clients);
  line("received", stats.publication.received);
  return out.str();
}

} // namespace mda
