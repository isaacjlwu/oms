#include "oms/oms.h"
#include "oms/matching_engine_gateway.h"
#include "test_common.h"

#include <string>
#include <vector>

namespace {

sim::NewOrder external(sim::OrderId id, sim::Side side, sim::Price price, sim::Quantity quantity) {
  sim::NewOrder order;
  order.event_time_ns = static_cast<sim::TimeNs>(id);
  order.order_id = id;
  order.instrument_id = 1;
  order.owner_id = 999999;
  order.side = side;
  order.price = price;
  order.quantity = quantity;
  return order;
}

struct Fixture {
  Fixture() : gateway({test_instrument()}), engine(test_risk(), gateway, test_account()) {
    gateway.connect();
    engine.drain_reports();
  }
  oms::MatchingEngineGateway gateway;
  oms::Oms engine;
};

void fill_partial_cancel_and_ioc() {
  Fixture fixture;
  fixture.gateway.submit_external(external(1000, sim::Side::Sell, 100, 4));
  CHECK(fixture.engine.submit(new_command()).ok());
  fixture.engine.drain_reports();
  const auto* order = fixture.engine.find_order("o1");
  CHECK(order != nullptr && order->status == oms::OrderStatus::PartiallyFilled);
  CHECK(order->cumulative_quantity == 4);
  CHECK(fixture.gateway.query_open_orders().orders.size() == 1);

  fixture.gateway.submit_external(external(1001, sim::Side::Sell, 100, 6));
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o1")->status == oms::OrderStatus::Filled);
  CHECK(fixture.engine.state().trades.size() == 2);
  CHECK(fixture.gateway.query_open_orders().empty());

  CHECK(fixture.engine.submit(new_command("c2", "o2", 10, 90)).ok());
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o2")->status == oms::OrderStatus::Accepted);
  CHECK(fixture.engine.submit(oms::CancelOrderCommand{"k2", "o2", 1002}).ok());
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o2")->status == oms::OrderStatus::Canceled);
  CHECK(fixture.engine.submit(oms::CancelOrderCommand{"k2", "o2", 1002}).duplicate);

  auto ioc = new_command("c3", "o3", 10, 90);
  ioc.time_in_force = oms::TimeInForce::IOC;
  CHECK(fixture.engine.submit(ioc).ok());
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o3")->status == oms::OrderStatus::Canceled);
  CHECK(fixture.engine.find_order("o3")->cumulative_quantity == 0);

  auto market = new_command("c4", "o4", 6, 102);
  market.price_type = oms::OrderPriceType::Counterparty;
  fixture.gateway.submit_external(external(1002, sim::Side::Sell, 102, 6));
  CHECK(fixture.engine.submit(market).ok());
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o4")->status == oms::OrderStatus::Filled);
  CHECK(fixture.engine.state().trades.back().price == 102);
}

void market_snapshot_drives_ioc_liquidity() {
  Fixture fixture;
  CHECK(fixture.engine.submit(new_command()).ok());
  fixture.engine.drain_reports();

  oms::MarketSnapshot market;
  market.instrument_id = "IF.TEST";
  market.last_price = 100;
  market.bid_price = 99;
  market.ask_price = 100;
  market.bid_quantity = 4;
  market.ask_quantity = 4;
  market.exchange_time_ns = 2000;
  market.receive_time_ns = 2001;
  CHECK(fixture.gateway.on_market(market));
  fixture.engine.drain_reports();
  const auto* order = fixture.engine.find_order("o1");
  CHECK(order != nullptr && order->cumulative_quantity == 4);
  CHECK(order->status == oms::OrderStatus::PartiallyFilled);

  market.ask_quantity = 6;
  market.exchange_time_ns = 2002;
  market.receive_time_ns = 2003;
  CHECK(fixture.gateway.on_market(market));
  fixture.engine.drain_reports();
  CHECK(fixture.engine.find_order("o1")->status == oms::OrderStatus::Filled);
  CHECK(fixture.engine.state().trades.size() == 2);
  CHECK(fixture.gateway.query_open_orders().empty());
}

void rejection_and_recovery() {
  oms::MatchingEngineGateway gateway({test_instrument()});
  std::vector<oms::ExecutionReport> reports;
  gateway.set_report_handler([&](const auto& report) { reports.push_back(report); });
  CHECK(gateway.connect());
  reports.clear();
  oms::NewOrderIntent intent;
  intent.order_id = "resting";
  intent.instrument_id = "IF.TEST";
  intent.owner_id = "owner";
  intent.account_id = "account";
  intent.strategy_id = "strategy";
  intent.side = oms::Side::Buy;
  intent.price = 90;
  intent.quantity = 10;
  CHECK(gateway.send_new(intent));
  CHECK(reports.size() == 1 && reports[0].type == oms::ReportType::Accepted);
  const auto state = gateway.capture_state();

  oms::MatchingEngineGateway restored({test_instrument()});
  std::string error;
  CHECK(restored.restore_state(state, &error));
  CHECK(restored.connected());
  auto open = restored.query_open_orders();
  CHECK(open.complete() && open.orders.size() == 1);
  CHECK(open.orders[0].intent.order_id == "resting");
  CHECK(open.orders[0].leaves_quantity == 10);
  restored.set_report_handler([&](const auto& report) { reports.push_back(report); });
  reports.clear();
  restored.submit_external(external(1000, sim::Side::Sell, 90, 10));
  CHECK(reports.size() == 1 && reports[0].type == oms::ReportType::Trade);
  CHECK(reports[0].order_id == "resting" && reports[0].leaves_quantity == 0);
  CHECK(restored.query_open_orders().empty());
  CHECK(restored.send_cancel({"k", "resting", {}}));
  CHECK(reports.back().type == oms::ReportType::CancelRejected);
}

}  // namespace

int main() {
  fill_partial_cancel_and_ioc();
  market_snapshot_drives_ioc_liquidity();
  rejection_and_recovery();
  return finish("matching_engine_gateway_tests");
}
