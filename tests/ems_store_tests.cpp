#include "oms/ems.h"
#include "oms/ems_store.h"

#include "test_common.h"

#include <string>
#include <unistd.h>
#include <utility>

namespace {

oms::MarketSnapshot market() {
  oms::MarketSnapshot snapshot;
  snapshot.instrument_id = "IF.TEST";
  snapshot.last_price = 100;
  snapshot.bid_price = 100;
  snapshot.ask_price = 101;
  snapshot.bid_quantity = 1000;
  snapshot.ask_quantity = 1000;
  snapshot.lower_limit = 1;
  snapshot.upper_limit = 10000;
  snapshot.receive_time_ns = 900;
  snapshot.exchange_time_ns = 900;
  snapshot.sequence = 1;
  return snapshot;
}

std::string shm_name(const char* suffix) {
  return "/oms_ems_test_" + std::to_string(static_cast<long>(::getpid())) + "_" + suffix;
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

void fill(Fixture& fixture, const std::string& order_id, oms::Quantity last,
          oms::Quantity cumulative) {
  const oms::Order* order = fixture.oms.find_order(order_id);
  CHECK(order != nullptr);
  if (order == nullptr) {
    return;
  }
  oms::ExecutionReport report;
  report.report_id = "fill-" + order_id + "-" + std::to_string(cumulative);
  report.order_id = order_id;
  report.type = oms::ReportType::Trade;
  report.last_quantity = last;
  report.cumulative_quantity = cumulative;
  report.leaves_quantity = order->command.quantity - cumulative;
  report.last_price = order->command.price;
  report.timestamp_ns = 2000;
  report.trade_id = report.report_id;
  fixture.gateway.emit(report);
  fixture.oms.drain_reports();
}

void test_iceberg_recovers_progress() {
  const std::string name = shm_name("iceberg");
  std::string error;
  (void)oms::EmsStore::unlink(name, error);
  oms::EmsStore store;
  CHECK(store.open(name, 8, error));
  Fixture fixture;
  {
    oms::Ems ems(fixture.oms, store);
    ems.update_market(market());
    oms::ParentOrderRequest request = parent("ice", 100, oms::AlgoType::Iceberg);
    request.child_quantity = 30;
    CHECK(ems.submit(request, 0).ok());
    const auto events = ems.on_timer(10);
    CHECK(events.size() == 1);
    fixture.oms.drain_reports();
    fill(fixture, "ice#1", 10, 10);
    (void)ems.on_timer(20);
    const oms::ParentOrderState* state = ems.find_parent("ice");
    CHECK(state != nullptr);
    CHECK(state->filled_quantity == 10);
  }
  {
    oms::Ems ems(fixture.oms, store);
    CHECK(ems.recover_from_store(error));
    ems.update_market(market());
    const oms::ParentOrderState* state = ems.find_parent("ice");
    CHECK(state != nullptr);
    if (state != nullptr) {
      CHECK(state->status == oms::ParentStatus::Running);
      CHECK(state->filled_quantity == 10);
      CHECK(state->sent_quantity == 30);
      CHECK(state->active_child_id == "ice#1");
      CHECK(state->request.child_quantity == 30);
    }
    fill(fixture, "ice#1", 20, 30);
    const auto events = ems.on_timer(30);
    CHECK(events.size() == 1);
    if (!events.empty()) {
      CHECK(events.front().child_order_id == "ice#2");
      const oms::Order* child = fixture.oms.find_order("ice#2");
      CHECK(child != nullptr);
      if (child != nullptr) {
        CHECK(child->command.quantity == 30);
      }
    }
  }
  store.close();
  (void)oms::EmsStore::unlink(name, error);
}

void test_twap_schedule_is_rebuilt() {
  const std::string name = shm_name("twap");
  std::string error;
  (void)oms::EmsStore::unlink(name, error);
  oms::EmsStore store;
  CHECK(store.open(name, 8, error));
  Fixture fixture;
  {
    oms::Ems ems(fixture.oms, store);
    ems.update_market(market());
    oms::ParentOrderRequest request = parent("twap", 100, oms::AlgoType::Twap);
    request.start_ns = 1000;
    request.end_ns = 5000;
    request.slice_count = 4;
    CHECK(ems.submit(request, 0).ok());
    CHECK(ems.on_timer(1000).size() == 1);
    fixture.oms.drain_reports();
    fill(fixture, "twap#1", 25, 25);
    CHECK(ems.on_timer(2000).size() == 1);
    fixture.oms.drain_reports();
  }
  {
    oms::Ems ems(fixture.oms, store);
    CHECK(ems.recover_from_store(error));
    ems.update_market(market());
    const oms::ParentOrderState* state = ems.find_parent("twap");
    CHECK(state != nullptr);
    if (state != nullptr) {
      CHECK(state->next_slice == 2);
      CHECK(state->slice_times.size() == 4);
      CHECK(state->slice_quantities.size() == 4);
      CHECK(state->filled_quantity == 25);
      CHECK(state->sent_quantity == 50);
    }
    fill(fixture, "twap#2", 25, 25);
    const auto events = ems.on_timer(3000);
    CHECK(events.size() == 1);
    if (!events.empty()) {
      CHECK(events.front().child_order_id == "twap#3");
    }
  }
  store.close();
  (void)oms::EmsStore::unlink(name, error);
}

void test_capacity_failure_is_reported() {
  const std::string name = shm_name("capacity");
  std::string error;
  (void)oms::EmsStore::unlink(name, error);
  oms::EmsStore store;
  CHECK(store.open(name, 1, error));
  Fixture fixture;
  oms::Ems ems(fixture.oms, store);
  ems.update_market(market());
  oms::ParentOrderRequest first = parent("p1", 10, oms::AlgoType::Iceberg);
  first.child_quantity = 5;
  CHECK(ems.submit(first, 0).ok());
  oms::ParentOrderRequest second_request = parent("p2", 10, oms::AlgoType::Iceberg);
  second_request.child_quantity = 5;
  const oms::EmsResult second = ems.submit(second_request, 0);
  CHECK(second.result.code == oms::ErrorCode::JournalError);
  CHECK(ems.find_parent("p2") == nullptr);
  CHECK(ems.find_parent("p1") != nullptr);
  store.close();
  (void)oms::EmsStore::unlink(name, error);
}

}  // namespace

int main() {
  test_iceberg_recovers_progress();
  test_twap_schedule_is_rebuilt();
  test_capacity_failure_is_reported();
  return finish("ems_store_tests");
}
