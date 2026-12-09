#include "oms/ems.h"

#include "test_common.h"

#include <string>

namespace {

oms::MarketSnapshot market(std::int64_t sequence = 1) {
  oms::MarketSnapshot snapshot;
  snapshot.instrument_id = "IF.TEST";
  snapshot.last_price = 100;
  snapshot.bid_price = 100;
  snapshot.ask_price = 101;
  snapshot.bid_quantity = 1000;
  snapshot.ask_quantity = 1000;
  snapshot.lower_limit = 1;
  snapshot.upper_limit = 10000;
  snapshot.exchange_time_ns = 900;
  snapshot.receive_time_ns = 900;
  snapshot.sequence = sequence;
  return snapshot;
}

void fill_child(Fixture& fixture, const std::string& order_id, oms::Quantity quantity,
                oms::Price price = 100) {
  const oms::Order* order = fixture.oms.find_order(order_id);
  CHECK(order != nullptr);
  if (order == nullptr) {
    return;
  }
  oms::ExecutionReport report;
  report.report_id = "fill-" + order_id + "-" + std::to_string(order->cumulative_quantity + quantity);
  report.order_id = order_id;
  report.type = oms::ReportType::Trade;
  report.last_quantity = quantity;
  report.cumulative_quantity = order->cumulative_quantity + quantity;
  report.leaves_quantity = order->command.quantity - report.cumulative_quantity;
  report.last_price = price;
  report.timestamp_ns = 2000;
  report.trade_id = report.report_id;
  fixture.gateway.emit(report);
  fixture.oms.drain_reports();
}

oms::ParentOrderRequest parent(std::string id, oms::Quantity quantity, oms::AlgoType algo) {
  oms::ParentOrderRequest request;
  request.parent_id = std::move(id);
  request.instrument_id = "IF.TEST";
  request.side = oms::Side::Buy;
  request.offset = oms::Offset::Open;
  request.quantity = quantity;
  request.algo = algo;
  request.start_ns = 0;
  request.owner_id = "owner";
  request.account_id = "account";
  request.strategy_id = "strategy";
  return request;
}

void test_twap() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market());

  oms::ParentOrderRequest request = parent("twap", 100, oms::AlgoType::Twap);
  request.start_ns = 1000;
  request.end_ns = 5000;
  request.slice_count = 4;
  CHECK(ems.submit(request, 0).ok());
  CHECK(ems.active_parent_count() == 1);

  for (int index = 1; index <= 4; ++index) {
    const auto events = ems.on_timer(static_cast<oms::TimeNs>(index * 1000));
    CHECK(events.size() == 1);
    if (events.size() != 1) {
      return;
    }
    CHECK(events.front().ok());
    const std::string expected = "twap#" + std::to_string(index);
    CHECK(events.front().child_order_id == expected);
    const oms::Order* child = fixture.oms.find_order(expected);
    CHECK(child != nullptr);
    if (child == nullptr) {
      return;
    }
    CHECK(child->command.quantity == 25);
    CHECK(child->command.price == 100);
    fill_child(fixture, expected, 25);
  }
  (void)ems.on_timer(5000);

  const oms::ParentOrderState* state = ems.find_parent("twap");
  CHECK(state != nullptr);
  CHECK(state->filled_quantity == 100);
  CHECK(state->status == oms::ParentStatus::Completed);
  CHECK(ems.active_parent_count() == 0);
}

void test_vwap_weights() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market());

  oms::ParentOrderRequest request = parent("vwap", 100, oms::AlgoType::Vwap);
  request.start_ns = 0;
  request.end_ns = 4000;
  request.slice_count = 4;
  request.volume_profile = {1, 2, 3, 4};
  CHECK(ems.submit(request, 0).ok());

  const oms::Quantity expected_quantities[] = {10, 20, 30, 40};
  for (int index = 1; index <= 4; ++index) {
    const auto events = ems.on_timer(static_cast<oms::TimeNs>((index - 1) * 1000));
    CHECK(events.size() == 1);
    if (events.size() != 1) {
      return;
    }
    const std::string expected = "vwap#" + std::to_string(index);
    CHECK(events.front().child_order_id == expected);
    const oms::Order* child = fixture.oms.find_order(expected);
    CHECK(child != nullptr);
    if (child == nullptr) {
      return;
    }
    CHECK(child->command.quantity == expected_quantities[index - 1]);
    fill_child(fixture, expected, expected_quantities[index - 1]);
  }
  (void)ems.on_timer(4000);

  const oms::ParentOrderState* state = ems.find_parent("vwap");
  CHECK(state != nullptr);
  CHECK(state->filled_quantity == 100);
  CHECK(state->status == oms::ParentStatus::Completed);
}

void test_pov_participation() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market());

  oms::ParentOrderRequest request = parent("pov", 30, oms::AlgoType::Pov);
  request.start_ns = 0;
  request.end_ns = 10000;
  request.child_quantity = 10;
  request.participation_ppm = 500000;
  request.slice_interval_ns = 1000;
  CHECK(ems.submit(request, 0).ok());

  auto tick = [&](oms::TimeNs now, oms::Quantity volume, oms::Quantity expected) {
    const auto events = ems.on_timer(now, volume);
    CHECK(events.size() == 1);
    if (events.size() != 1) {
      return;
    }
    const std::string child_id = events.front().child_order_id;
    const oms::Order* child = fixture.oms.find_order(child_id);
    CHECK(child != nullptr);
    if (child == nullptr) {
      return;
    }
    CHECK(child->command.quantity == expected);
    fill_child(fixture, child_id, expected);
  };

  tick(0, 4, 2);
  const auto gated = ems.on_timer(500, 10);
  CHECK(gated.empty());
  tick(1000, 6, 3);
  tick(2000, 20, 10);
  tick(3000, 20, 10);
  tick(4000, 20, 5);
  (void)ems.on_timer(5000);

  const oms::ParentOrderState* state = ems.find_parent("pov");
  CHECK(state != nullptr);
  CHECK(state->filled_quantity == 30);
  CHECK(state->status == oms::ParentStatus::Completed);
}

void test_iceberg() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market(true));

  oms::ParentOrderRequest request = parent("ice", 100, oms::AlgoType::Iceberg);
  request.child_quantity = 30;
  CHECK(ems.submit(request, 0).ok());

  const oms::Quantity expected_quantities[] = {30, 30, 30, 10};
  for (int index = 1; index <= 4; ++index) {
    const auto events = ems.on_timer(static_cast<oms::TimeNs>(index * 10));
    CHECK(events.size() == 1);
    if (events.size() != 1) {
      return;
    }
    const std::string expected = "ice#" + std::to_string(index);
    CHECK(events.front().child_order_id == expected);
    const oms::Order* child = fixture.oms.find_order(expected);
    CHECK(child != nullptr);
    if (child == nullptr) {
      return;
    }
    CHECK(child->command.quantity == expected_quantities[index - 1]);
    fill_child(fixture, expected, expected_quantities[index - 1]);
  }
  (void)ems.on_timer(100);

  const oms::ParentOrderState* state = ems.find_parent("ice");
  CHECK(state != nullptr);
  CHECK(state->filled_quantity == 100);
  CHECK(state->status == oms::ParentStatus::Completed);
  CHECK(fixture.gateway.external_new_count() == 4);
}

void test_cancel_parent() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market());

  oms::ParentOrderRequest request = parent("ice", 100, oms::AlgoType::Iceberg);
  request.child_quantity = 30;
  CHECK(ems.submit(request, 0).ok());
  const auto events = ems.on_timer(10);
  CHECK(events.size() == 1);
  fixture.oms.drain_reports();

  CHECK(ems.cancel("ice", 20).ok());
  fixture.oms.drain_reports();
  const oms::ParentOrderState* state = ems.find_parent("ice");
  CHECK(state != nullptr);
  CHECK(state->status == oms::ParentStatus::Canceled);
  CHECK(state->sent_quantity == 30);
  CHECK(fixture.gateway.external_cancel_count() == 1);

  const auto after = ems.on_timer(30);
  CHECK(after.empty());
  CHECK(fixture.gateway.external_new_count() == 1);
}

void test_validation() {
  Fixture fixture;
  oms::Ems ems(fixture.oms);
  ems.update_market(market());

  oms::ParentOrderRequest invalid = parent("bad", 100, oms::AlgoType::Iceberg);
  invalid.child_quantity = 0;
  CHECK(ems.submit(invalid, 0).result.code == oms::ErrorCode::RiskRejected);

  invalid = parent("bad", 100, oms::AlgoType::Iceberg);
  invalid.child_quantity = 101;
  CHECK(ems.submit(invalid, 0).result.code == oms::ErrorCode::RiskRejected);

  oms::ParentOrderRequest zero = parent("zero", 0, oms::AlgoType::Twap);
  CHECK(ems.submit(zero, 0).result.code == oms::ErrorCode::RiskRejected);

  oms::ParentOrderRequest vwap = parent("vwap", 100, oms::AlgoType::Vwap);
  vwap.slice_count = 4;
  vwap.volume_profile = {1, 2, 3};
  CHECK(ems.submit(vwap, 0).result.code == oms::ErrorCode::RiskRejected);

  oms::ParentOrderRequest pov = parent("pov", 100, oms::AlgoType::Pov);
  pov.participation_ppm = 0;
  CHECK(ems.submit(pov, 0).result.code == oms::ErrorCode::RiskRejected);

  oms::ParentOrderRequest ok = parent("ok", 10, oms::AlgoType::Twap);
  CHECK(ems.submit(ok, 0).ok());
  CHECK(ems.submit(ok, 0).result.code == oms::ErrorCode::CommandConflict);

  CHECK(ems.cancel("missing", 0).code == oms::ErrorCode::UnknownOrder);
  (void)ems.on_timer(0);
  fixture.oms.drain_reports();
  fill_child(fixture, "ok#1", 10);
  (void)ems.on_timer(1);
  CHECK(ems.cancel("ok", 2).code == oms::ErrorCode::InvalidState);
}

}  // namespace

int main() {
  test_twap();
  test_vwap_weights();
  test_pov_participation();
  test_iceberg();
  test_cancel_parent();
  test_validation();
  return finish("ems_tests");
}
