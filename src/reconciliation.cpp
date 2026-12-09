#include "oms/reconciliation.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>
#include <variant>

namespace oms {
namespace {

std::string number(std::int64_t value) { return std::to_string(value); }

std::string trade_identity(const Trade& trade) {
  return trade.trade_id.empty() ? trade.report_id : trade.trade_id;
}

void compare_position(const std::string& instrument_id, const Position& local,
                      const Position& broker, std::vector<ReconciliationBreak>& breaks) {
  const auto compare_bucket = [&](std::string_view name, const PositionBucket& left,
                                  const PositionBucket& right) {
    if (left.quantity != right.quantity) {
      breaks.push_back(ReconciliationBreak{"position",
                                           instrument_id + ":" + std::string(name),
                                           number(left.quantity), number(right.quantity)});
    }
  };
  compare_bucket("long_today", local.long_today, broker.long_today);
  compare_bucket("long_yesterday", local.long_yesterday, broker.long_yesterday);
  compare_bucket("short_today", local.short_today, broker.short_today);
  compare_bucket("short_yesterday", local.short_yesterday, broker.short_yesterday);
}

std::string csv_field(std::string_view value) {
  if (value.find_first_of(",\"\n") == std::string_view::npos) {
    return std::string(value);
  }
  std::string result = "\"";
  for (const char character : value) {
    if (character == '"') {
      result += "\"\"";
    } else {
      result += character;
    }
  }
  result += '"';
  return result;
}

}  // namespace

ReconciliationReport reconcile_with_broker(const OmsState& state, const BrokerSnapshot& snapshot) {
  ReconciliationReport report;
  report.local_orders = state.orders.size();
  report.broker_orders = snapshot.orders.size();
  report.local_trades = state.trades.size();
  report.broker_trades = snapshot.trades.size();
  report.cash_difference = state.account.cash - snapshot.account.cash;
  if (!snapshot.complete()) {
    report.breaks.push_back(ReconciliationBreak{"snapshot", "", "complete", "incomplete"});
    return report;
  }
  report.complete = true;
  if (report.cash_difference != 0) {
    report.breaks.push_back(ReconciliationBreak{"cash", "", number(state.account.cash),
                                                number(snapshot.account.cash)});
  }

  std::set<std::string, std::less<>> instruments;
  for (const auto& [instrument_id, position] : state.account.positions) {
    (void)position;
    instruments.insert(instrument_id);
  }
  for (const auto& [instrument_id, position] : snapshot.account.positions) {
    (void)position;
    instruments.insert(instrument_id);
  }
  for (const std::string& instrument_id : instruments) {
    const Position empty;
    const auto local = state.account.positions.find(instrument_id);
    const auto broker = snapshot.account.positions.find(instrument_id);
    compare_position(instrument_id, local == state.account.positions.end() ? empty : local->second,
                     broker == snapshot.account.positions.end() ? empty : broker->second,
                     report.breaks);
  }

  std::map<std::string, const BrokerOrder*, std::less<>> broker_orders;
  for (const BrokerOrder& order : snapshot.orders) {
    if (!broker_orders.emplace(order.intent.order_id, &order).second) {
      report.breaks.push_back(ReconciliationBreak{"order", order.intent.order_id, "", "duplicate"});
    }
  }
  for (const auto& [order_id, order] : state.orders) {
    const auto broker = broker_orders.find(order_id);
    if (broker == broker_orders.end()) {
      report.breaks.push_back(ReconciliationBreak{"order", order_id, "present", "missing"});
      continue;
    }
    const BrokerOrder& external = *broker->second;
    if (order.cumulative_quantity != external.cumulative_quantity) {
      report.breaks.push_back(ReconciliationBreak{"order", order_id + ":cumulative",
                                                  number(order.cumulative_quantity),
                                                  number(external.cumulative_quantity)});
    }
    const Quantity local_leaves = order.command.quantity - order.cumulative_quantity;
    if (local_leaves != external.leaves_quantity) {
      report.breaks.push_back(ReconciliationBreak{"order", order_id + ":leaves",
                                                  number(local_leaves),
                                                  number(external.leaves_quantity)});
    }
    if (order.status != external.status) {
      report.breaks.push_back(ReconciliationBreak{"order", order_id + ":status",
                                                  to_string(order.status),
                                                  to_string(external.status)});
    }
    broker_orders.erase(broker);
  }
  for (const auto& [order_id, order] : broker_orders) {
    (void)order;
    report.breaks.push_back(ReconciliationBreak{"order", order_id, "missing", "present"});
  }

  std::map<std::string, const Trade*, std::less<>> broker_trades;
  for (const Trade& trade : snapshot.trades) {
    const std::string identity = trade_identity(trade);
    if (identity.empty() || !broker_trades.emplace(identity, &trade).second) {
      report.breaks.push_back(ReconciliationBreak{"trade", identity, "", "duplicate"});
    }
  }
  for (const Trade& trade : state.trades) {
    const std::string identity = trade_identity(trade);
    const auto broker = broker_trades.find(identity);
    if (broker == broker_trades.end()) {
      report.breaks.push_back(ReconciliationBreak{"trade", identity, "present", "missing"});
      continue;
    }
    const Trade& external = *broker->second;
    if (trade.order_id != external.order_id || trade.instrument_id != external.instrument_id ||
        trade.side != external.side || trade.price != external.price ||
        trade.quantity != external.quantity) {
      report.breaks.push_back(ReconciliationBreak{"trade", identity + ":content", "different",
                                                  "different"});
    }
    broker_trades.erase(broker);
  }
  for (const auto& [identity, trade] : broker_trades) {
    (void)trade;
    report.breaks.push_back(ReconciliationBreak{"trade", identity, "missing", "present"});
  }

  report.matched = report.breaks.empty();
  return report;
}

AuditSummary summarize_audit(const OmsState& state) {
  AuditSummary summary;
  summary.commands = state.commands.size();
  summary.orders = state.orders.size();
  summary.trades = state.trades.size();
  summary.reconcile_required = state.reconcile_required.size();
  summary.kill_switch_global = state.kill_switch.global;
  summary.kill_switch_accounts = state.kill_switch.accounts.size();
  summary.kill_switch_strategies = state.kill_switch.strategies.size();
  for (const auto& [order_id, order] : state.orders) {
    (void)order_id;
    if (active(order.status)) {
      ++summary.active_orders;
    }
  }
  for (const auto& [command_id, record] : state.commands) {
    (void)command_id;
    if (record.result.code == ErrorCode::RiskRejected || record.result.risk != RiskReason::None) {
      ++summary.risk_rejected_commands;
    }
  }
  return summary;
}

std::string audit_csv(const OmsState& state) {
  std::ostringstream output;
  output << "kind,id,instrument,side,quantity,price,status,detail\n";
  for (const auto& [order_id, order] : state.orders) {
    output << "order," << csv_field(order_id) << ',' << csv_field(order.command.instrument_id)
           << ',' << (order.command.side == Side::Buy ? "Buy" : "Sell") << ','
           << order.command.quantity << ',' << order.command.price << ','
           << to_string(order.status) << ',' << csv_field(order.command.strategy_id) << '\n';
  }
  for (const Trade& trade : state.trades) {
    output << "trade," << csv_field(trade_identity(trade)) << ','
           << csv_field(trade.instrument_id) << ',' << (trade.side == Side::Buy ? "Buy" : "Sell")
           << ',' << trade.quantity << ',' << trade.price << ",Trade,"
           << csv_field(trade.order_id) << '\n';
  }
  for (const auto& [command_id, record] : state.commands) {
    if (record.result.code != ErrorCode::RiskRejected &&
        record.result.risk == RiskReason::None) {
      continue;
    }
    const NewOrderCommand* command = std::get_if<NewOrderCommand>(&record.command);
    output << "rejected," << csv_field(command_id) << ','
           << (command == nullptr ? "" : csv_field(command->instrument_id)) << ','
           << (command == nullptr ? "" : (command->side == Side::Buy ? "Buy" : "Sell")) << ','
           << (command == nullptr ? 0 : command->quantity) << ','
           << (command == nullptr ? 0 : command->price) << ",Rejected,"
           << csv_field(record.result.detail) << '\n';
  }
  return output.str();
}

bool write_audit_csv(const std::filesystem::path& path, const OmsState& state) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output << audit_csv(state);
  return static_cast<bool>(output);
}

}  // namespace oms
