#include "oms/risk_control.h"

#include "oms/oms.h"
#include "test_common.h"

#include <memory>
#include <string>
#include <vector>

namespace {

void test_shadow_compare() {
  oms::RiskConfig baseline_config = test_risk_config();
  baseline_config.max_order_quantity = 100;
  oms::RiskConfig candidate_config = baseline_config;
  candidate_config.max_order_quantity = 10;
  const oms::RiskEngine baseline = test_risk(baseline_config);
  const oms::RiskEngine candidate = test_risk(candidate_config);
  const oms::OmsState state = [] {
    oms::OmsState value;
    value.account.cash = 100000000;
    return value;
  }();
  const std::vector<oms::NewOrderCommand> commands{new_command("c1", "o1", 50, 100)};

  const auto decisions = oms::shadow_compare(baseline, candidate, commands, state);
  CHECK(decisions.size() == 1);
  if (!decisions.empty()) {
    CHECK(decisions.front().baseline == oms::RiskReason::None);
    CHECK(decisions.front().candidate == oms::RiskReason::QuantityLimit);
  }
  CHECK(oms::shadow_compare(baseline, baseline, commands, state).empty());
}

void test_config_store_double_buffer() {
  oms::RiskConfig initial = test_risk_config();
  initial.max_order_quantity = 100;
  oms::RiskConfigStore store(initial);
  const std::shared_ptr<const oms::RiskConfig> before = store.current();
  CHECK(before->max_order_quantity == 100);
  CHECK(store.generation() == 1);

  oms::RiskConfig next = initial;
  next.max_order_quantity = 10;
  CHECK(store.publish(next) == 2);
  CHECK(store.generation() == 2);
  CHECK(store.current()->max_order_quantity == 10);
  CHECK(before->max_order_quantity == 100);
}

void test_execution_metrics() {
  oms::ExecutionMetrics metrics;
  metrics.record_submit("o1", 1000);
  metrics.record_report(report("a1", "o1", oms::ReportType::Accepted), 1500);
  metrics.record_report(trade("t1", "o1", 10, 10), 2000);
  metrics.record_report(report("x1", "o1", oms::ReportType::Canceled), 2500);
  metrics.record_report(report("unknown", "nope", oms::ReportType::Accepted), 2600);

  const oms::ExecutionMetricsSnapshot snapshot = metrics.snapshot();
  CHECK(snapshot.submitted == 1);
  CHECK(snapshot.accepted == 1);
  CHECK(snapshot.rejected == 0);
  CHECK(snapshot.canceled == 1);
  CHECK(snapshot.trade_reports == 1);
  CHECK(snapshot.traded_notional == 1000);
  CHECK(snapshot.o2r.count == 1);
  CHECK(snapshot.o2r.p50 == 500);
  CHECK(snapshot.o2trade.count == 1);
  CHECK(snapshot.o2trade.p50 == 1000);

  metrics.record_submit("o2", 3000);
  metrics.record_report(report("r2", "o2", oms::ReportType::Rejected), 3200);
  const oms::ExecutionMetricsSnapshot second = metrics.snapshot();
  CHECK(second.rejected == 1);
  CHECK(second.o2r.count == 2);

  metrics.reset();
  const oms::ExecutionMetricsSnapshot cleared = metrics.snapshot();
  CHECK(cleared.submitted == 0);
  CHECK(cleared.o2r.count == 0);
  CHECK(cleared.o2trade.count == 0);
}

void test_oms_hot_config_update() {
  Fixture fixture;
  oms::RiskConfig tightened = test_risk_config();
  tightened.max_order_quantity = 10;
  CHECK(fixture.oms.set_risk_config(tightened).ok());
  const oms::Result rejected = fixture.oms.submit(new_command("c2", "o2", 50, 100));
  CHECK(rejected.code == oms::ErrorCode::RiskRejected);
  CHECK(rejected.risk == oms::RiskReason::QuantityLimit);

  CHECK(fixture.oms.set_risk_config(test_risk_config()).ok());
  CHECK(fixture.oms.submit(new_command("c3", "o3", 50, 100)).ok());
}

}  // namespace

int main() {
  test_shadow_compare();
  test_config_store_double_buffer();
  test_execution_metrics();
  test_oms_hot_config_update();
  return finish("risk_control_tests");
}
