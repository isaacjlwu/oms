#include "oms/reconciliation.h"

#include "test_common.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

oms::BrokerOrder broker_order(const oms::Order& order) {
  oms::BrokerOrder result;
  result.intent.command_id = order.command.command_id;
  result.intent.order_id = order.command.order_id;
  result.intent.instrument_id = order.command.instrument_id;
  result.intent.side = order.command.side;
  result.intent.price = order.command.price;
  result.intent.quantity = order.command.quantity;
  result.intent.owner_id = order.command.owner_id;
  result.intent.account_id = order.command.account_id;
  result.intent.strategy_id = order.command.strategy_id;
  result.intent.offset = order.command.offset;
  result.intent.time_in_force = order.command.time_in_force;
  result.intent.price_type = order.command.price_type;
  result.intent.market_instrument_id = order.command.market_instrument_id;
  result.intent.binding = order.binding;
  result.status = order.status;
  result.cumulative_quantity = order.cumulative_quantity;
  result.leaves_quantity = order.command.quantity - order.cumulative_quantity;
  return result;
}

oms::BrokerSnapshot snapshot_from(const oms::OmsState& state) {
  oms::BrokerSnapshot snapshot;
  snapshot.generation = 1;
  snapshot.trading_day = "20261209";
  snapshot.instruments_status = oms::QueryStatus::Complete;
  snapshot.margin_status = oms::QueryStatus::Complete;
  snapshot.fee_status = oms::QueryStatus::Complete;
  snapshot.funds_status = oms::QueryStatus::Complete;
  snapshot.positions_status = oms::QueryStatus::Complete;
  snapshot.orders_status = oms::QueryStatus::Complete;
  snapshot.trades_status = oms::QueryStatus::Complete;
  snapshot.account = state.account;
  snapshot.trades = state.trades;
  for (const auto& [order_id, order] : state.orders) {
    (void)order_id;
    snapshot.orders.push_back(broker_order(order));
  }
  return snapshot;
}

void test_matching_snapshot() {
  Fixture fixture;
  CHECK(fixture.oms.submit(new_command("c1", "o1", 10, 100)).ok());
  fixture.oms.drain_reports();

  const oms::ReconciliationReport accepted =
      oms::reconcile_with_broker(fixture.oms.state(), snapshot_from(fixture.oms.state()));
  CHECK(accepted.complete);
  CHECK(accepted.matched);
  CHECK(accepted.breaks.empty());
  CHECK(accepted.cash_difference == 0);
  CHECK(accepted.local_orders == 1);
  CHECK(accepted.local_trades == 0);

  fixture.gateway.emit(trade("t1", "o1", 10, 10));
  fixture.oms.drain_reports();
  const oms::ReconciliationReport filled =
      oms::reconcile_with_broker(fixture.oms.state(), snapshot_from(fixture.oms.state()));
  CHECK(filled.matched);
  CHECK(filled.local_trades == 1);
  CHECK(filled.broker_trades == 1);
}

void test_breaks_are_reported() {
  Fixture fixture;
  CHECK(fixture.oms.submit(new_command("c1", "o1", 10, 100)).ok());
  fixture.oms.drain_reports();
  fixture.gateway.emit(trade("t1", "o1", 10, 10));
  fixture.oms.drain_reports();

  oms::BrokerSnapshot broken = snapshot_from(fixture.oms.state());
  broken.account.cash += 1;
  broken.account.positions["IF.TEST"].long_today.quantity += 1;
  broken.orders.clear();
  broken.trades.clear();

  const oms::ReconciliationReport report =
      oms::reconcile_with_broker(fixture.oms.state(), broken);
  CHECK(report.complete);
  CHECK(!report.matched);
  CHECK(report.cash_difference == -1);
  CHECK(report.breaks.size() >= 4);
  bool cash_break = false;
  bool position_break = false;
  bool order_break = false;
  bool trade_break = false;
  for (const auto& item : report.breaks) {
    cash_break = cash_break || item.scope == "cash";
    position_break = position_break || item.scope == "position";
    order_break = order_break || item.scope == "order";
    trade_break = trade_break || item.scope == "trade";
  }
  CHECK(cash_break);
  CHECK(position_break);
  CHECK(order_break);
  CHECK(trade_break);
}

void test_incomplete_snapshot_is_not_clean() {
  Fixture fixture;
  CHECK(fixture.oms.submit(new_command("c1", "o1", 10, 100)).ok());
  fixture.oms.drain_reports();

  oms::BrokerSnapshot incomplete = snapshot_from(fixture.oms.state());
  incomplete.funds_status = oms::QueryStatus::Failed;
  const oms::ReconciliationReport report =
      oms::reconcile_with_broker(fixture.oms.state(), incomplete);
  CHECK(!report.complete);
  CHECK(!report.matched);
  CHECK(!report.breaks.empty());
}

void test_audit_summary_and_csv() {
  Fixture fixture;
  CHECK(fixture.oms.submit(new_command("c1", "o1", 10, 100)).ok());
  CHECK(fixture.oms.submit(new_command("bad", "bad", 10, 0)).code ==
        oms::ErrorCode::RiskRejected);
  fixture.oms.drain_reports();

  oms::AuditSummary summary = oms::summarize_audit(fixture.oms.state());
  CHECK(summary.commands == 2);
  CHECK(summary.orders == 1);
  CHECK(summary.active_orders == 1);
  CHECK(summary.trades == 0);
  CHECK(summary.risk_rejected_commands == 1);

  fixture.gateway.emit(trade("t1", "o1", 10, 10));
  fixture.oms.drain_reports();
  summary = oms::summarize_audit(fixture.oms.state());
  CHECK(summary.orders == 1);
  CHECK(summary.active_orders == 0);
  CHECK(summary.trades == 1);

  const std::string csv = oms::audit_csv(fixture.oms.state());
  CHECK(csv.find("order,o1") != std::string::npos);
  CHECK(csv.find("trade,t1") != std::string::npos);
  CHECK(csv.find("rejected,bad") != std::string::npos);

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "oms_audit_test.csv";
  std::filesystem::remove(path);
  CHECK(oms::write_audit_csv(path, fixture.oms.state()));
  CHECK(std::filesystem::exists(path));
  CHECK(std::filesystem::file_size(path) > 0);
  std::filesystem::remove(path);
}

}  // namespace

int main() {
  test_matching_snapshot();
  test_breaks_are_reported();
  test_incomplete_snapshot_is_not_clean();
  test_audit_summary_and_csv();
  return finish("reconciliation_tests");
}
