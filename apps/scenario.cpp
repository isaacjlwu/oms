#include "oms/oms.h"

#include <iostream>

int main() {
  oms::Instrument instrument{"IF.TEST", 1, 1, 100, 1, 10000, 0};
  oms::RiskConfig risk_config;
  risk_config.max_order_quantity = 1000;
  risk_config.max_order_notional = 1000000;
  oms::Account account;
  account.cash = 1000000;
  oms::SimulatedGateway gateway(42);
  gateway.set_auto_cancel(false);
  oms::Oms oms(oms::RiskEngine({{instrument.id, instrument}}, risk_config), gateway, account);
  gateway.connect();
  oms.drain_reports();

  const oms::NewOrderCommand command{"scenario-new-1", "scenario-order-1", instrument.id,
                                     oms::Side::Buy, 100, 10, 1000};
  const auto submitted = oms.submit(command);
  oms.drain_reports();
  std::cout << "submit=" << static_cast<unsigned>(submitted.code)
            << " status=" << oms::to_string(oms.find_order(command.order_id)->status) << '\n';

  oms::ExecutionReport execution;
  execution.report_id = "scenario-trade-1";
  execution.order_id = command.order_id;
  execution.type = oms::ReportType::Trade;
  execution.last_quantity = 4;
  execution.cumulative_quantity = 4;
  execution.leaves_quantity = 6;
  execution.last_price = 99;
  execution.timestamp_ns = 1001;
  const auto filled = oms.apply(execution);
  std::cout << "trade=" << static_cast<unsigned>(filled.code)
            << " status=" << oms::to_string(oms.find_order(command.order_id)->status)
            << " cash=" << oms.state().account.cash
            << " reserved=" << oms.state().account.buy_reserved << '\n';

  const auto canceled = oms.submit(oms::CancelOrderCommand{"scenario-cancel-1", command.order_id, 1002});
  oms::ExecutionReport cancel_report;
  cancel_report.report_id = "scenario-canceled-1";
  cancel_report.order_id = command.order_id;
  cancel_report.type = oms::ReportType::Canceled;
  const auto cancel_applied = oms.apply(cancel_report);
  std::cout << "cancel=" << static_cast<unsigned>(canceled.code)
            << " report=" << static_cast<unsigned>(cancel_applied.code)
            << " status=" << oms::to_string(oms.find_order(command.order_id)->status)
            << " reserved=" << oms.state().account.buy_reserved << '\n';
  gateway.disconnect();
  oms.drain_reports();
  return submitted.ok() && filled.ok() && canceled.ok() && cancel_applied.ok() ? 0 : 1;
}
