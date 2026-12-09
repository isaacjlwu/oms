#include "oms/intraday_risk.h"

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

oms::Account empty_account(oms::Money cash = 1000000) {
  oms::Account account;
  account.cash = cash;
  return account;
}

struct Book {
  explicit Book(oms::Money cash = 1000000)
      : oms(test_risk(), gateway, empty_account(cash)) {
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

std::map<std::string, oms::Instrument, std::less<>> instruments() {
  return {{"IF.TEST", test_instrument()}};
}

void test_daily_loss_flatten_and_kill_switch() {
  Book book;
  oms::IntradayRiskConfig config;
  config.max_daily_loss = 1000;
  config.flatten_on_breach = true;
  config.block_on_breach = true;
  oms::IntradayRiskMonitor monitor(book.oms, instruments(), config);

  CHECK(book.oms.apply(market(1, 100, 100)).ok());
  const oms::IntradayMetrics baseline = monitor.evaluate(100);
  CHECK(baseline.daily_pnl == 0);

  CHECK(book.oms.submit(new_command("c1", "o1", 100, 100)).ok());
  book.oms.drain_reports();
  fill_all(book, "o1");
  CHECK(book.oms.apply(market(2, 1, 200)).ok());

  const oms::IntradayMetrics metrics = monitor.evaluate(200);
  CHECK(metrics.realized_pnl == 0);
  CHECK(metrics.unrealized_pnl == -9900);
  CHECK(metrics.daily_pnl == -9900);
  CHECK(metrics.equity == 990100);
  CHECK(metrics.gross_lots == 100);
  CHECK(metrics.gross_notional == 100);
  CHECK(metrics.net_notional == 100);
  CHECK(metrics.drawdown == 9900);

  CHECK(monitor.breaches().size() == 1);
  if (!monitor.breaches().empty()) {
    CHECK(monitor.breaches().front().rule == "max_daily_loss");
  }
  CHECK(monitor.triggered());
  CHECK(book.oms.state().kill_switch.global);
  CHECK(book.gateway.external_new_count() == 2);

  const oms::Order* flatten = book.oms.find_order("risk-flatten:IF.TEST:3:1");
  CHECK(flatten != nullptr);
  if (flatten != nullptr) {
    CHECK(flatten->command.side == oms::Side::Sell);
    CHECK(flatten->command.offset == oms::Offset::CloseToday);
    CHECK(flatten->command.quantity == 100);
    CHECK(flatten->command.price == 1);
    CHECK(flatten->command.time_in_force == oms::TimeInForce::IOC);
  }

  const auto actions = monitor.actions().size();
  CHECK(actions >= 2);
  (void)monitor.evaluate(300);
  CHECK(book.gateway.external_new_count() == 2);
  CHECK(monitor.actions().size() == actions);
}

void test_exposure_breach_blocks_without_flatten() {
  Book book;
  oms::IntradayRiskConfig config;
  config.max_gross_lots = 50;
  config.block_on_breach = true;
  oms::IntradayRiskMonitor monitor(book.oms, instruments(), config);

  CHECK(book.oms.apply(market(1, 100, 100)).ok());
  CHECK(monitor.evaluate(100).daily_pnl == 0);
  CHECK(book.oms.submit(new_command("c1", "o1", 100, 100)).ok());
  book.oms.drain_reports();
  fill_all(book, "o1");

  const oms::IntradayMetrics metrics = monitor.evaluate(200);
  CHECK(metrics.gross_lots == 100);
  CHECK(monitor.breaches().size() == 1);
  if (!monitor.breaches().empty()) {
    CHECK(monitor.breaches().front().rule == "max_gross_lots");
  }
  CHECK(book.oms.state().kill_switch.global);
  CHECK(book.gateway.external_new_count() == 1);
}

void test_margin_utilization_breach() {
  Book book(10000000);
  oms::IntradayRiskConfig config;
  config.max_margin_utilization_ppm = 50000;
  config.block_on_breach = false;
  oms::IntradayRiskMonitor monitor(book.oms, instruments(), config);

  CHECK(book.oms.apply(market(1, 100, 100)).ok());
  CHECK(monitor.evaluate(100).margin_utilization_ppm == 0);
  CHECK(book.oms.submit(new_command("c1", "o1", 10000, 100)).ok());
  book.oms.drain_reports();

  const oms::IntradayMetrics metrics = monitor.evaluate(200);
  CHECK(metrics.margin_utilization_ppm == 100000);
  CHECK(monitor.breaches().size() == 1);
  if (!monitor.breaches().empty()) {
    CHECK(monitor.breaches().front().rule == "max_margin_utilization");
  }
  CHECK(!book.oms.state().kill_switch.global);
}

void test_reset_clears_latch() {
  Book book;
  oms::IntradayRiskConfig config;
  config.max_daily_loss = 1;
  config.block_on_breach = false;
  oms::IntradayRiskMonitor monitor(book.oms, instruments(), config);
  CHECK(book.oms.apply(market(1, 100, 100)).ok());
  (void)monitor.evaluate(100);
  CHECK(book.oms.submit(new_command("c1", "o1", 100, 100)).ok());
  book.oms.drain_reports();
  fill_all(book, "o1");
  CHECK(book.oms.apply(market(2, 1, 200)).ok());
  (void)monitor.evaluate(200);
  CHECK(monitor.triggered());
  monitor.reset();
  CHECK(!monitor.triggered());
  CHECK(monitor.breaches().empty());
  CHECK(monitor.actions().empty());
  (void)monitor.evaluate(300);
  CHECK(monitor.triggered());
}

}  // namespace

int main() {
  test_daily_loss_flatten_and_kill_switch();
  test_exposure_breach_blocks_without_flatten();
  test_margin_utilization_breach();
  test_reset_clears_latch();
  return finish("intraday_risk_tests");
}
