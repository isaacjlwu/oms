#pragma once

#include "oms/domain.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace oms {

class Oms;

struct IntradayRiskConfig {
  Money max_daily_loss{0};
  Money max_drawdown{0};
  Quantity max_gross_lots{0};
  Money max_gross_notional{0};
  Money max_net_notional{0};
  std::uint32_t max_margin_utilization_ppm{0};
  bool flatten_on_breach{false};
  bool block_on_breach{true};
  // Empty means a global kill switch; otherwise the switch is account scoped.
  std::string account_id;
};

struct IntradayMetrics {
  Money equity{0};
  Money realized_pnl{0};
  Money unrealized_pnl{0};
  Money daily_pnl{0};
  Money peak_equity{0};
  Money drawdown{0};
  Quantity gross_lots{0};
  Money gross_notional{0};
  Money net_notional{0};
  std::uint32_t margin_utilization_ppm{0};
  bool operator==(const IntradayMetrics&) const = default;
};

struct IntradayBreach {
  std::string rule;
  std::int64_t value{0};
  std::int64_t limit{0};
  bool operator==(const IntradayBreach&) const = default;
};

// Side-car monitor. It never runs on the OMS write path: the caller invokes
// evaluate() from a monitoring thread or timer, and any breach is expressed as
// an OMS kill switch and, optionally, IOC close orders submitted through OMS.
class IntradayRiskMonitor {
 public:
  IntradayRiskMonitor(Oms& oms, std::map<std::string, Instrument, std::less<>> instruments,
                      IntradayRiskConfig config);

  IntradayMetrics evaluate(TimeNs now_ns);
  const IntradayMetrics& metrics() const { return metrics_; }
  const std::vector<IntradayBreach>& breaches() const { return breaches_; }
  const std::vector<std::string>& actions() const { return actions_; }
  bool triggered() const { return triggered_; }
  void reset();

 private:
  void trigger(TimeNs now_ns);
  void flatten_positions(TimeNs now_ns);
  void block_new_orders(TimeNs now_ns);
  void flatten_bucket(std::string_view instrument_id, Side side, Offset offset, Quantity quantity,
                      TimeNs now_ns);

  Oms& oms_;
  std::map<std::string, Instrument, std::less<>> instruments_;
  IntradayRiskConfig config_;
  IntradayMetrics metrics_;
  std::vector<IntradayBreach> breaches_;
  std::vector<std::string> actions_;
  Money initial_equity_{0};
  Money peak_equity_{0};
  bool initialized_{false};
  bool triggered_{false};
  std::uint64_t flatten_sequence_{0};
};

}  // namespace oms
