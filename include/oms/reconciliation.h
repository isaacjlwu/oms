#pragma once

#include "oms/domain.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace oms {

struct ReconciliationBreak {
  std::string scope;
  std::string key;
  std::string local_value;
  std::string broker_value;
  bool operator==(const ReconciliationBreak&) const = default;
};

struct ReconciliationReport {
  bool complete{false};
  bool matched{false};
  Money cash_difference{0};
  std::size_t local_orders{0};
  std::size_t broker_orders{0};
  std::size_t local_trades{0};
  std::size_t broker_trades{0};
  std::vector<ReconciliationBreak> breaks;
  bool operator==(const ReconciliationReport&) const = default;
};

// Compares the OMS state with a broker snapshot without mutating either side.
// An incomplete snapshot is reported as unmatched, never as a clean close.
ReconciliationReport reconcile_with_broker(const OmsState& state, const BrokerSnapshot& snapshot);

struct AuditSummary {
  std::size_t commands{0};
  std::size_t orders{0};
  std::size_t active_orders{0};
  std::size_t trades{0};
  std::size_t risk_rejected_commands{0};
  std::size_t reconcile_required{0};
  bool kill_switch_global{false};
  std::size_t kill_switch_accounts{0};
  std::size_t kill_switch_strategies{0};
  bool operator==(const AuditSummary&) const = default;
};

AuditSummary summarize_audit(const OmsState& state);
std::string audit_csv(const OmsState& state);
bool write_audit_csv(const std::filesystem::path& path, const OmsState& state);

}  // namespace oms
