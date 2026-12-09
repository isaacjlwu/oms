#pragma once

#include "oms/domain.h"
#include "oms/risk.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace oms {

struct ShadowDecision {
  std::string command_id;
  RiskReason baseline{RiskReason::None};
  RiskReason candidate{RiskReason::None};
  bool operator==(const ShadowDecision&) const = default;
};

// Evaluates a candidate rule set against a captured OMS state without changing
// orders. It reports only commands where the pass/reject decision or reason
// differs from the live engine.
std::vector<ShadowDecision> shadow_compare(const RiskEngine& baseline, const RiskEngine& candidate,
                                           const std::vector<NewOrderCommand>& commands,
                                           const OmsState& state);

// Double-buffered configuration publication. Readers keep the configuration
// snapshot they loaded; a publisher swaps in a new immutable snapshot.
class RiskConfigStore {
 public:
  explicit RiskConfigStore(RiskConfig initial);
  std::shared_ptr<const RiskConfig> current() const { return current_.load(); }
  std::uint64_t generation() const { return generation_.load(); }
  std::uint64_t publish(RiskConfig next);

 private:
  std::atomic<std::shared_ptr<const RiskConfig>> current_;
  std::atomic<std::uint64_t> generation_{1};
};

struct LatencySummary {
  std::uint64_t count{0};
  std::int64_t p50{0};
  std::int64_t p95{0};
  std::int64_t p99{0};
  std::int64_t p999{0};
  bool operator==(const LatencySummary&) const = default;
};

struct ExecutionMetricsSnapshot {
  std::uint64_t submitted{0};
  std::uint64_t accepted{0};
  std::uint64_t rejected{0};
  std::uint64_t canceled{0};
  std::uint64_t trade_reports{0};
  Money traded_notional{0};
  LatencySummary o2r;
  LatencySummary o2trade;
  bool operator==(const ExecutionMetricsSnapshot&) const = default;
};

class ExecutionMetrics {
 public:
  void record_submit(std::string order_id, TimeNs now_ns);
  void record_report(const ExecutionReport& report, TimeNs now_ns);
  ExecutionMetricsSnapshot snapshot() const;
  void reset();

 private:
  struct Pending {
    TimeNs submit_ns{0};
    bool responded{false};
    bool traded{false};
  };

  std::map<std::string, Pending, std::less<>> pending_;
  std::vector<TimeNs> o2r_;
  std::vector<TimeNs> o2trade_;
  std::uint64_t submitted_{0};
  std::uint64_t accepted_{0};
  std::uint64_t rejected_{0};
  std::uint64_t canceled_{0};
  std::uint64_t trade_reports_{0};
  Money traded_notional_{0};
};

}  // namespace oms
