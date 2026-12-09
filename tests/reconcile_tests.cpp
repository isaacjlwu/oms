#include "test_common.h"

namespace {

oms::BrokerSnapshot complete_snapshot(std::uint64_t generation = 1) {
  oms::BrokerSnapshot snapshot;
  snapshot.generation = generation;
  snapshot.trading_day = "20261127";
  snapshot.instruments_status = oms::QueryStatus::Complete;
  snapshot.margin_status = oms::QueryStatus::Complete;
  snapshot.fee_status = oms::QueryStatus::Complete;
  snapshot.funds_status = oms::QueryStatus::Complete;
  snapshot.positions_status = oms::QueryStatus::Complete;
  snapshot.orders_status = oms::QueryStatus::Complete;
  snapshot.trades_status = oms::QueryStatus::Complete;
  snapshot.account = test_account();
  return snapshot;
}

oms::BrokerOrder broker_order(const oms::Order& order) {
  oms::BrokerOrder external;
  external.intent = oms::NewOrderIntent{order.command.command_id,
                                        order.command.order_id,
                                        order.command.instrument_id,
                                        order.command.side,
                                        order.command.price,
                                        order.command.quantity,
                                        order.command.owner_id,
                                        order.command.account_id,
                                        order.command.strategy_id,
                                        order.command.offset,
                                        order.command.time_in_force,
                                        order.command.price_type,
                                        order.command.market_instrument_id,
                                        order.binding};
  external.status = order.status;
  external.cumulative_quantity = order.cumulative_quantity;
  external.leaves_quantity = order.command.quantity - order.cumulative_quantity;
  return external;
}

void completeness_and_empty_snapshot() {
  Fixture fixture;
  auto snapshot = complete_snapshot();
  CHECK(fixture.oms.apply_snapshot(snapshot).ok());
  CHECK(fixture.oms.state().snapshot_health.at("funds") == oms::QueryStatus::Complete);
  CHECK(fixture.oms.state().broker_snapshot_generation == 1);

  snapshot.generation = 2;
  snapshot.account.cash = 1;
  snapshot.funds_status = oms::QueryStatus::Failed;
  CHECK(fixture.oms.apply_snapshot(snapshot).code == oms::ErrorCode::SnapshotConflict);
  CHECK(fixture.oms.state().account.cash == test_account().cash);
  CHECK(fixture.oms.state().kill_switch.global);
  CHECK(fixture.oms.state().snapshot_health.at("funds") == oms::QueryStatus::Failed);
  CHECK(fixture.oms.submit(new_command()).risk == oms::RiskReason::KillSwitch);
}

void matching_conflict_and_stale_snapshot() {
  Fixture fixture;
  fixture.gateway.set_auto_accept(false);
  CHECK(fixture.oms.submit(new_command()).ok());
  auto snapshot = complete_snapshot(2);
  snapshot.orders.push_back(broker_order(*fixture.oms.find_order("o1")));
  CHECK(fixture.oms.apply_snapshot(snapshot).ok());
  CHECK(!fixture.oms.state().kill_switch.global);

  auto stale = snapshot;
  stale.generation = 1;
  stale.account.cash = 42;
  CHECK(fixture.oms.apply_snapshot(stale).code == oms::ErrorCode::SnapshotConflict);
  CHECK(fixture.oms.state().account.cash == test_account().cash);
  CHECK(fixture.oms.state().broker_snapshot_generation == 2);

  auto conflict = complete_snapshot(3);
  conflict.orders = snapshot.orders;
  conflict.orders[0].intent.price += 1;
  const auto hash = fixture.oms.hash();
  CHECK(fixture.oms.apply_snapshot(conflict).code == oms::ErrorCode::SnapshotConflict);
  CHECK(fixture.oms.state().account.cash == test_account().cash);
  CHECK(fixture.oms.state().kill_switch.global);
  CHECK(fixture.oms.hash() != hash);
}

void unique_adoption_cancel_and_external_conflict() {
  Fixture fixture;
  oms::BrokerOrder external;
  external.intent = oms::NewOrderIntent{"old-command", "external-old", "IF.TEST", oms::Side::Buy,
                                        100, 1, "owner", "account", "old-strategy",
                                        oms::Offset::Open, oms::TimeInForce::GFD,
                                        oms::OrderPriceType::Limit, "IF.TEST", {}};
  external.intent.binding.broker_id = "broker";
  external.intent.binding.investor_id = "investor";
  external.intent.binding.trading_day = "20261127";
  external.intent.binding.order_ref = "7";
  external.intent.binding.exchange_id = "SHFE";
  external.intent.binding.order_sys_id = "99";
  external.status = oms::OrderStatus::Accepted;
  external.leaves_quantity = 1;
  CHECK(fixture.gateway.send_new(external.intent));
  fixture.oms.drain_reports();

  auto snapshot = complete_snapshot();
  snapshot.orders.push_back(external);
  CHECK(fixture.oms.apply_snapshot(snapshot).code == oms::ErrorCode::SnapshotConflict);
  CHECK(fixture.oms.state().reconcile_required.contains("external-old"));
  CHECK(fixture.oms.adopt_order(external).ok());
  CHECK(fixture.oms.apply_snapshot(snapshot).ok());
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"adopt-cancel", "external-old", 1001}).ok());
  fixture.oms.drain_reports();
  CHECK(fixture.oms.find_order("external-old")->status == oms::OrderStatus::Canceled);
  CHECK(fixture.gateway.external_cancel_count() == 1);
}

void snapshot_trade_dedup_and_sequence_validation() {
  Fixture fixture;
  fixture.gateway.set_auto_accept(false);
  CHECK(fixture.oms.submit(new_command()).ok());
  auto first = trade("snapshot-report-1", "o1", 3, 3, 99);
  first.trade_id = "match-1";
  CHECK(fixture.oms.apply(first).ok());

  auto snapshot = complete_snapshot(1);
  auto external = broker_order(*fixture.oms.find_order("o1"));
  snapshot.orders.push_back(external);
  snapshot.trades.push_back(oms::Trade{"snapshot-report-1", "o1", "IF.TEST", oms::Side::Buy,
                                       99, 3, 1001, "match-1", oms::Offset::Open,
                                       "owner", "account", "strategy"});
  const auto snapshot_result = fixture.oms.apply_snapshot(snapshot);
  CHECK(snapshot_result.ok());
  CHECK(fixture.oms.state().trades.size() == 1);
  CHECK(fixture.oms.state().account.cash == test_account().cash);

  Fixture new_trade;
  new_trade.gateway.set_auto_accept(false);
  CHECK(new_trade.oms.submit(new_command()).ok());
  auto filled = complete_snapshot(1);
  auto filled_order = broker_order(*new_trade.oms.find_order("o1"));
  filled_order.status = oms::OrderStatus::Filled;
  filled_order.cumulative_quantity = 10;
  filled_order.leaves_quantity = 0;
  filled.orders.push_back(filled_order);
  filled.trades.push_back(oms::Trade{"snapshot-report-new", "o1", "IF.TEST", oms::Side::Buy,
                                     99, 10, 1001, "match-new", oms::Offset::Open,
                                     "owner", "account", "strategy"});
  filled.account.cash = 777;
  filled.account.positions["IF.TEST"].long_today.quantity = 10;
  CHECK(new_trade.oms.apply_snapshot(filled).ok());
  CHECK(new_trade.oms.state().account.cash == 777);
  CHECK(new_trade.oms.state().account.positions.at("IF.TEST").long_today.quantity == 10);
  CHECK(new_trade.oms.find_order("o1")->status == oms::OrderStatus::Filled);
  CHECK(new_trade.oms.state().trades.size() == 1);

  Fixture out_of_order;
  out_of_order.gateway.set_auto_accept(false);
  CHECK(out_of_order.oms.submit(new_command()).ok());
  auto invalid = complete_snapshot(1);
  auto invalid_order = broker_order(*out_of_order.oms.find_order("o1"));
  invalid_order.cumulative_quantity = 11;
  invalid_order.leaves_quantity = -1;
  invalid_order.status = oms::OrderStatus::PartiallyFilled;
  invalid.orders.push_back(invalid_order);
  invalid.trades.push_back(oms::Trade{"snapshot-report-2", "o1", "IF.TEST", oms::Side::Buy,
                                      100, 11, 1002, "match-2", oms::Offset::Open,
                                      "owner", "account", "strategy"});
  const auto cash = out_of_order.oms.state().account.cash;
  CHECK(out_of_order.oms.apply_snapshot(invalid).code == oms::ErrorCode::SnapshotConflict);
  CHECK(out_of_order.oms.state().account.cash == cash);
  CHECK(out_of_order.oms.state().trades.empty());
  CHECK(out_of_order.oms.find_order("o1")->cumulative_quantity == 0);
}

void query_status_is_not_an_empty_book() {
  oms::SimulatedGateway gateway;
  gateway.set_query_status(oms::QueryStatus::Unsupported);
  const auto result = gateway.query_open_orders();
  CHECK(!result.complete());
  CHECK(result.status == oms::QueryStatus::Unsupported);
  CHECK(result.orders.empty());
  gateway.set_query_status(oms::QueryStatus::Complete);
  CHECK(gateway.query_open_orders().complete());
}

}  // namespace

int main() {
  completeness_and_empty_snapshot();
  matching_conflict_and_stale_snapshot();
  unique_adoption_cancel_and_external_conflict();
  snapshot_trade_dedup_and_sequence_validation();
  query_status_is_not_an_empty_book();
  return finish("reconcile_tests");
}
