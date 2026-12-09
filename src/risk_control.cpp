#include "oms/risk_control.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

std::int64_t percentile(std::vector<TimeNs> values, int percent) {
  if (values.empty()) {
    return 0;
  }
  std::sort(values.begin(), values.end());
  const std::size_t index = (values.size() - 1) * static_cast<std::size_t>(percent) / 100;
  return values[index];
}

LatencySummary summarize(std::vector<TimeNs> values) {
  LatencySummary summary;
  summary.count = static_cast<std::uint64_t>(values.size());
  summary.p50 = percentile(values, 50);
  summary.p95 = percentile(values, 95);
  summary.p99 = percentile(values, 99);
  summary.p999 = percentile(values, 999);
  return summary;
}

}  // namespace

std::vector<ShadowDecision> shadow_compare(const RiskEngine& baseline, const RiskEngine& candidate,
                                           const std::vector<NewOrderCommand>& commands,
                                           const OmsState& state) {
  std::vector<ShadowDecision> decisions;
  for (const NewOrderCommand& command : commands) {
    const RiskPlan live = baseline.check_new(command, state);
    const RiskPlan shadow = candidate.check_new(command, state);
    if (live.ok() == shadow.ok() && live.result.risk == shadow.result.risk) {
      continue;
    }
    decisions.push_back(ShadowDecision{command.command_id, live.result.risk, shadow.result.risk});
  }
  return decisions;
}

RiskConfigStore::RiskConfigStore(RiskConfig initial)
    : current_(std::make_shared<const RiskConfig>(std::move(initial))) {}

std::uint64_t RiskConfigStore::publish(RiskConfig next) {
  current_.store(std::make_shared<const RiskConfig>(std::move(next)));
  return generation_.fetch_add(1) + 1;
}

void ExecutionMetrics::record_submit(std::string order_id, TimeNs now_ns) {
  ++submitted_;
  Pending pending;
  pending.submit_ns = now_ns;
  pending_[std::move(order_id)] = pending;
}

void ExecutionMetrics::record_report(const ExecutionReport& report, TimeNs now_ns) {
  const auto found = pending_.find(report.order_id);
  if (found == pending_.end()) {
    return;
  }
  Pending& pending = found->second;
  switch (report.type) {
    case ReportType::Accepted:
      if (!pending.responded) {
        pending.responded = true;
        o2r_.push_back(now_ns - pending.submit_ns);
      }
      ++accepted_;
      break;
    case ReportType::Rejected:
      if (!pending.responded) {
        pending.responded = true;
        o2r_.push_back(now_ns - pending.submit_ns);
      }
      ++rejected_;
      break;
    case ReportType::Trade: {
      if (!pending.traded) {
        pending.traded = true;
        o2trade_.push_back(now_ns - pending.submit_ns);
      }
      ++trade_reports_;
      const WideInteger notional = static_cast<WideInteger>(report.last_price) * report.last_quantity;
      WideInteger total = static_cast<WideInteger>(traded_notional_) + notional;
      if (total > std::numeric_limits<Money>::max()) {
        total = std::numeric_limits<Money>::max();
      } else if (total < std::numeric_limits<Money>::min()) {
        total = std::numeric_limits<Money>::min();
      }
      traded_notional_ = static_cast<Money>(total);
      break;
    }
    case ReportType::Canceled:
      ++canceled_;
      break;
    case ReportType::CancelAccepted:
    case ReportType::CancelRejected:
    case ReportType::SessionConnected:
    case ReportType::SessionDisconnected:
    case ReportType::ReconcileRequired:
      break;
  }
}

ExecutionMetricsSnapshot ExecutionMetrics::snapshot() const {
  ExecutionMetricsSnapshot result;
  result.submitted = submitted_;
  result.accepted = accepted_;
  result.rejected = rejected_;
  result.canceled = canceled_;
  result.trade_reports = trade_reports_;
  result.traded_notional = traded_notional_;
  result.o2r = summarize(o2r_);
  result.o2trade = summarize(o2trade_);
  return result;
}

void ExecutionMetrics::reset() {
  pending_.clear();
  o2r_.clear();
  o2trade_.clear();
  submitted_ = 0;
  accepted_ = 0;
  rejected_ = 0;
  canceled_ = 0;
  trade_reports_ = 0;
  traded_notional_ = 0;
}

}  // namespace oms
