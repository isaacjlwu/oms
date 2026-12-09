#include "oms/failover_gateway.h"

#include "oms/gateway.h"
#include "test_common.h"

#include <cstddef>
#include <string>
#include <utility>

namespace {

class ScriptedGateway final : public oms::TradeGateway {
 public:
  bool connect_ok{true};
  bool send_ok{true};
  oms::OpenOrderQueryResult query_result;
  std::size_t new_count{0};
  std::size_t cancel_count{0};

  bool connect() override {
    if (!connect_ok) {
      return false;
    }
    connected_ = true;
    return true;
  }
  void disconnect() override { connected_ = false; }
  bool connected() const override { return connected_; }
  bool send_new(const oms::NewOrderIntent&) override {
    ++new_count;
    return send_ok && connected_;
  }
  bool send_cancel(const oms::CancelOrderIntent&) override {
    ++cancel_count;
    return send_ok && connected_;
  }
  oms::OpenOrderQueryResult query_open_orders() override { return query_result; }
  void set_report_handler(ReportHandler handler) override { handler_ = std::move(handler); }
  void emit(const oms::ExecutionReport& report) {
    if (handler_) {
      handler_(report);
    }
  }

 private:
  bool connected_{false};
  ReportHandler handler_;
};

oms::NewOrderIntent intent(std::string order_id = "o1") {
  oms::NewOrderIntent value;
  value.command_id = "c-" + order_id;
  value.order_id = std::move(order_id);
  value.instrument_id = "IF.TEST";
  value.side = oms::Side::Buy;
  value.price = 100;
  value.quantity = 1;
  return value;
}

void test_starts_on_primary() {
  ScriptedGateway primary;
  oms::SimulatedGateway secondary(7);
  oms::FailoverGateway failover(primary, secondary);
  CHECK(failover.connect());
  CHECK(failover.using_primary());
  CHECK(failover.failover_count() == 0);
  CHECK(failover.send_new(intent()));
  CHECK(primary.new_count == 1);
  CHECK(secondary.external_new_count() == 0);
}

void test_connect_falls_back_to_secondary() {
  ScriptedGateway primary;
  primary.connect_ok = false;
  oms::SimulatedGateway secondary(7);
  oms::FailoverGateway failover(primary, secondary);
  CHECK(failover.connect());
  CHECK(!failover.using_primary());
  CHECK(failover.failover_count() == 1);
  CHECK(failover.connected());
}

void test_send_failure_retries_once_on_standby() {
  ScriptedGateway primary;
  primary.send_ok = false;
  oms::SimulatedGateway secondary(7);
  oms::FailoverGateway failover(primary, secondary);
  CHECK(failover.connect());
  CHECK(failover.send_new(intent()));
  CHECK(primary.new_count == 1);
  CHECK(secondary.external_new_count() == 1);
  CHECK(!failover.using_primary());
  CHECK(failover.failover_count() == 1);
}

void test_query_failover() {
  ScriptedGateway primary;
  primary.query_result.status = oms::QueryStatus::Failed;
  primary.query_result.error = "primary query failed";
  oms::SimulatedGateway secondary(7);
  oms::FailoverGateway failover(primary, secondary);
  CHECK(failover.connect());
  const oms::OpenOrderQueryResult result = failover.query_open_orders();
  CHECK(result.status == oms::QueryStatus::Complete);
  CHECK(!failover.using_primary());
  CHECK(failover.failover_count() == 1);
}

void test_reports_forwarded_after_switch() {
  ScriptedGateway primary;
  primary.send_ok = false;
  oms::SimulatedGateway secondary(7);
  oms::FailoverGateway failover(primary, secondary);
  CHECK(failover.connect());
  CHECK(failover.send_new(intent()));
  int reports = 0;
  failover.set_report_handler([&reports](const oms::ExecutionReport&) { ++reports; });
  oms::ExecutionReport connected;
  connected.report_id = "session";
  connected.type = oms::ReportType::SessionConnected;
  secondary.emit(connected);
  CHECK(reports == 1);
}

}  // namespace

int main() {
  test_starts_on_primary();
  test_connect_falls_back_to_secondary();
  test_send_failure_retries_once_on_standby();
  test_query_failover();
  test_reports_forwarded_after_switch();
  return finish("failover_gateway_tests");
}
