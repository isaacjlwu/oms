#include "oms/oms.h"

#include "test_common.h"

#include <string>

namespace {

oms::MarketSnapshot market(std::int64_t sequence, oms::Price last, oms::TimeNs receive_time) {
  oms::MarketSnapshot snapshot;
  snapshot.instrument_id = "IF.TEST";
  snapshot.last_price = last;
  snapshot.bid_price = last;
  snapshot.ask_price = last + 1;
  snapshot.bid_quantity = 1000;
  snapshot.ask_quantity = 1000;
  snapshot.lower_limit = 1;
  snapshot.upper_limit = 10000;
  snapshot.exchange_time_ns = receive_time;
  snapshot.receive_time_ns = receive_time;
  snapshot.sequence = sequence;
  return snapshot;
}

oms::Account cash_account(oms::Money cash) {
  oms::Account account;
  account.cash = cash;
  return account;
}

struct Book {
  explicit Book(oms::RiskConfig config = test_risk_config(), oms::Money cash = 1000000)
      : oms(test_risk(config, test_instrument()), gateway, cash_account(cash)) {
    gateway.connect();
    oms.drain_reports();
  }

  oms::SimulatedGateway gateway;
  oms::Oms oms;
};

void fill_all(Book& book, const std::string& order_id) {
  const oms::Order* order = book.oms.find_order(order_id);
  CHECK(order != nullptr);
  if (order == nullptr) {
    return;
  }
  oms::ExecutionReport report;
  report.report_id = "fill-" + order_id;
  report.order_id = order_id;
  report.type = oms::ReportType::Trade;
  report.last_quantity = order->command.quantity;
  report.cumulative_quantity = order->command.quantity;
  report.leaves_quantity = 0;
  report.last_price = order->command.price;
  report.timestamp_ns = 1000;
  report.trade_id = report.report_id;
  book.gateway.emit(report);
  book.oms.drain_reports();
}

void test_portfolio_gross_limit() {
  oms::RiskConfig config = test_risk_config();
  config.max_portfolio_gross_notional = 5000;
  Book book(config);
  const oms::Result result = book.oms.submit(new_command("c1", "o1", 100, 100));
  CHECK(result.code == oms::ErrorCode::RiskRejected);
  CHECK(result.risk == oms::RiskReason::PortfolioGross);
}

void test_portfolio_net_limit() {
  oms::RiskConfig config = test_risk_config();
  config.max_portfolio_net_notional = 5000;
  Book book(config);
  const oms::Result result = book.oms.submit(new_command("c2", "o2", 100, 100));
  CHECK(result.code == oms::ErrorCode::RiskRejected);
  CHECK(result.risk == oms::RiskReason::PortfolioNet);
}

void test_margin_utilization_limit() {
  oms::RiskConfig config = test_risk_config();
  config.max_margin_utilization_ppm = 50000;
  Book book(config, 10000000);
  const oms::Result result = book.oms.submit(new_command("c3", "o3", 10000, 100));
  CHECK(result.code == oms::ErrorCode::RiskRejected);
  CHECK(result.risk == oms::RiskReason::MarginUtilization);
}

void test_daily_loss_blocks_new_open_only() {
  oms::RiskConfig config = test_risk_config();
  config.max_daily_loss = 500;
  Book book(config);
  CHECK(book.oms.apply(market(1, 100, 100)).ok());
  CHECK(book.oms.submit(new_command("open", "open", 10, 100)).ok());
  book.oms.drain_reports();
  fill_all(book, "open");
  CHECK(book.oms.apply(market(2, 1, 200)).ok());

  const oms::Result blocked = book.oms.submit(new_command("open2", "open2", 10, 100));
  CHECK(blocked.code == oms::ErrorCode::RiskRejected);
  CHECK(blocked.risk == oms::RiskReason::DailyLossLimit);

  oms::NewOrderCommand close = new_command("close", "close", 10, 1, oms::Side::Sell);
  close.offset = oms::Offset::CloseToday;
  CHECK(book.oms.submit(close).ok());
}

}  // namespace

int main() {
  test_portfolio_gross_limit();
  test_portfolio_net_limit();
  test_margin_utilization_limit();
  test_daily_loss_blocks_new_open_only();
  return finish("account_risk_tests");
}
