#pragma once

#include "oms/oms.h"

#include <iostream>
#include <memory>
#include <string>

inline int failures = 0;
inline std::uint64_t checks = 0;

#define CHECK(expression)                                                        \
  do {                                                                           \
    ++checks;                                                                    \
    if (!(expression)) {                                                         \
      ++failures;                                                                \
      std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: "           \
                << #expression << '\n';                                          \
    }                                                                            \
  } while (false)

inline int finish(const char* name) {
  std::cout << name << ": " << checks << " checks, " << failures << " failures\n";
  return failures == 0 ? 0 : 1;
}

inline oms::Instrument test_instrument() {
  return oms::Instrument{"IF.TEST", 1, 1, 100, 1, 10000, 0};
}

inline oms::RiskConfig test_risk_config() {
  oms::RiskConfig config;
  config.max_order_quantity = 10000;
  config.max_order_notional = 1000000000;
  return config;
}

inline oms::RiskEngine test_risk(oms::RiskConfig config = test_risk_config(),
                                 oms::Instrument instrument = test_instrument()) {
  return oms::RiskEngine({{instrument.id, std::move(instrument)}}, config);
}

inline oms::Account test_account() {
  oms::Account account;
  account.cash = 100000000;
  account.positions["IF.TEST"].long_yesterday.quantity = 10000;
  return account;
}

struct Fixture {
  explicit Fixture(oms::RiskConfig config = test_risk_config(),
                   oms::Account account = test_account(),
                   oms::Instrument instrument = test_instrument())
      : gateway(7), oms(test_risk(config, instrument), gateway, account) {
    gateway.connect();
    oms.drain_reports();
  }

  oms::SimulatedGateway gateway;
  oms::Oms oms;
};

inline oms::NewOrderCommand new_command(std::string command_id = "c1",
                                        std::string order_id = "o1",
                                        oms::Quantity quantity = 10,
                                        oms::Price price = 100,
                                        oms::Side side = oms::Side::Buy) {
  return oms::NewOrderCommand{std::move(command_id), std::move(order_id), "IF.TEST", side,
                              price, quantity, 1000, "owner", "account", "strategy",
                              oms::Offset::Open, oms::TimeInForce::GFD, oms::OrderPriceType::Limit,
                              "IF.TEST"};
}

inline oms::ExecutionReport report(std::string id, std::string order_id,
                                   oms::ReportType type) {
  oms::ExecutionReport result;
  result.report_id = std::move(id);
  result.order_id = std::move(order_id);
  result.type = type;
  result.timestamp_ns = 1001;
  return result;
}

inline oms::ExecutionReport trade(std::string id, std::string order_id,
                                  oms::Quantity last, oms::Quantity cumulative,
                                  oms::Price price = 100) {
  auto result = report(std::move(id), std::move(order_id), oms::ReportType::Trade);
  result.last_quantity = last;
  result.cumulative_quantity = cumulative;
  result.leaves_quantity = 10 - cumulative;
  result.last_price = price;
  return result;
}
