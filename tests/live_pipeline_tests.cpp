#include "test_common.h"

#include "oms/live_pipeline.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace {

live::OrderIntent valid_intent() {
  live::OrderIntent intent{};
  intent.tick_id = 44;
  intent.instrument_sequence = 9;
  intent.order_id = 7;
  intent.market_published_mono_ns = 1000;
  intent.strategy_read_mono_ns = 1001;
  intent.strategy_published_mono_ns = 1002;
  std::strcpy(intent.instrument, "rb2705");
  std::strcpy(intent.exchange, "SHFE");
  intent.price = 2856.0;
  intent.lower_limit = 2700.0;
  intent.upper_limit = 3000.0;
  intent.quantity = 1;
  intent.side = live::Side::Buy;
  intent.offset = live::Offset::Open;
  intent.time_in_force = live::TimeInForce::IOC;
  return intent;
}

void test_live_risk() {
  oms::live_pipeline::RiskLimits limits;
  limits.max_order_quantity = 2;
  limits.max_order_notional = 6000.0;
  limits.max_market_age_ns = 1000;
  auto decision = oms::live_pipeline::evaluate_risk(valid_intent(), 2000, 2001, limits);
  CHECK(decision.approved == 1);
  CHECK(decision.reason_code == 0);
  CHECK(decision.risk_read_mono_ns == 2000 && decision.risk_published_mono_ns == 2001);
  CHECK(decision.intent.tick_id == 44 && decision.intent.order_id == 7);
  CHECK(oms::live_pipeline::fixed_string(decision.reason) == "approved");

  auto intent = valid_intent();
  intent.quantity = 0;
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::InvalidQuantity));

  intent = valid_intent();
  intent.quantity = 3;
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::QuantityLimit));

  intent = valid_intent();
  intent.price = std::numeric_limits<double>::quiet_NaN();
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::InvalidPrice));
  intent.price = std::numeric_limits<double>::infinity();
  CHECK(oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits).approved == 0);

  intent = valid_intent();
  intent.quantity = 2;
  intent.price = 3000.0;
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 1);
  intent.price = 3000.5;
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::NotionalLimit));

  intent = valid_intent();
  intent.price = 2699.0;
  decision = oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::PriceBand));
  intent.price = 3001.0;
  CHECK(oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits).approved == 0);
  intent = valid_intent();
  intent.price = 2700.0;
  CHECK(oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits).approved == 1);
  intent.price = 3000.0;
  CHECK(oms::live_pipeline::evaluate_risk(intent, 2000, 2001, limits).approved == 1);

  intent = valid_intent();
  decision = oms::live_pipeline::evaluate_risk(intent, 2001, 2002, limits);
  CHECK(decision.approved == 0);
  CHECK(decision.reason_code ==
        static_cast<std::uint8_t>(oms::live_pipeline::RiskReasonCode::StaleMarket));
  CHECK(oms::live_pipeline::evaluate_risk(intent, 999, 1000, limits).approved == 0);
  intent.market_published_mono_ns = 0;
  CHECK(oms::live_pipeline::evaluate_risk(intent, 1000, 1001, limits).approved == 0);
}

void test_price_and_order_conversion() {
  oms::Price price = 0;
  CHECK(oms::live_pipeline::price_from_double(2856.0, 1, price) && price == 2856);
  CHECK(oms::live_pipeline::price_from_double(2850.0, 10, price) && price == 2850);
  CHECK(!oms::live_pipeline::price_from_double(2856.0, 10, price));
  CHECK(!oms::live_pipeline::price_from_double(0.1, 1, price));
  CHECK(!oms::live_pipeline::price_from_double(0.0, 1, price));
  CHECK(!oms::live_pipeline::price_from_double(-1.0, 1, price));
  CHECK(!oms::live_pipeline::price_from_double(2856.0, 0, price));
  CHECK(!oms::live_pipeline::price_from_double(std::numeric_limits<double>::quiet_NaN(), 1, price));
  CHECK(!oms::live_pipeline::price_from_double(std::numeric_limits<double>::infinity(), 1, price));

  live::RiskDecision decision{};
  decision.intent = valid_intent();
  decision.approved = 1;
  std::string error;
  auto converted = oms::live_pipeline::make_new_order_intent(decision, 1, "rb2705", "SHFE",
                                                              "investor", error);
  CHECK(converted.has_value());
  CHECK(converted && converted->order_id == "7" && converted->command_id == "live-command:7");
  CHECK(converted && converted->instrument_id == "rb2705" && converted->price == 2856 &&
        converted->quantity == 1);
  CHECK(converted && converted->side == oms::Side::Buy && converted->offset == oms::Offset::Open &&
        converted->time_in_force == oms::TimeInForce::IOC);
  CHECK(converted && converted->price_type == oms::OrderPriceType::Limit &&
        converted->account_id == "investor" && converted->strategy_id == "live_strategy");

  CHECK(!oms::live_pipeline::make_new_order_intent(decision, 10, "rb2705", "SHFE", "investor",
                                                    error));
  CHECK(!oms::live_pipeline::make_new_order_intent(decision, 1, "other", "SHFE", "investor",
                                                    error));
  decision.approved = 0;
  CHECK(!oms::live_pipeline::make_new_order_intent(decision, 1, "rb2705", "SHFE", "investor",
                                                    error));
  decision.approved = 1;
  decision.intent.offset = live::Offset::Close;
  CHECK(!oms::live_pipeline::make_new_order_intent(decision, 1, "rb2705", "SHFE", "investor",
                                                    error));
}

void test_event_conversion() {
  live::RiskDecision decision{};
  decision.intent = valid_intent();
  decision.approved = 1;
  oms::BrokerBinding binding;
  binding.order_ref = "12";
  binding.order_sys_id = "345";
  auto event = oms::live_pipeline::make_submission_event(
      decision, binding, live::OrderEventType::Submitted, 100, 110);
  CHECK(event.type == live::OrderEventType::Submitted && event.order_id == 7 && event.tick_id == 44);
  CHECK(event.instrument_sequence == 9 && event.send_enter_mono_ns == 100 &&
        event.send_return_mono_ns == 110 && event.callback_mono_ns == 0);
  CHECK(oms::live_pipeline::fixed_string(event.order_ref) == "12");
  CHECK(oms::live_pipeline::fixed_string(event.order_sys_id) == "345");
  CHECK(event.leaves_quantity == 1);

  oms::ExecutionReport report;
  report.report_id = "report-1";
  report.order_id = "7";
  report.type = oms::ReportType::Accepted;
  report.leaves_quantity = 1;
  report.timestamp_ns = 999999999999LL;
  auto converted =
      oms::live_pipeline::make_execution_event(report, decision, binding, 5000, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::Accepted);
  CHECK(converted && converted->callback_mono_ns == 5000 && converted->callback_mono_ns != report.timestamp_ns);
  CHECK(converted && converted->send_enter_mono_ns == 100 && converted->send_return_mono_ns == 110);

  report.type = oms::ReportType::Trade;
  report.cumulative_quantity = 1;
  report.leaves_quantity = 2;
  report.last_quantity = 1;
  report.last_price = 2856;
  converted = oms::live_pipeline::make_execution_event(report, decision, binding, 5001, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::PartiallyFilled);
  CHECK(converted && converted->cumulative_quantity == 1 && converted->leaves_quantity == 2 &&
        converted->last_quantity == 1 && converted->last_price == 2856.0);
  report.cumulative_quantity = 3;
  report.leaves_quantity = 0;
  converted = oms::live_pipeline::make_execution_event(report, decision, binding, 5002, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::Filled);

  report.type = oms::ReportType::Accepted;
  report.cumulative_quantity = 1;
  report.leaves_quantity = 2;
  converted = oms::live_pipeline::make_execution_event(report, decision, binding, 5003, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::PartiallyFilled);
  report.type = oms::ReportType::Rejected;
  converted = oms::live_pipeline::make_execution_event(report, decision, binding, 5004, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::Rejected);
  report.type = oms::ReportType::Canceled;
  converted = oms::live_pipeline::make_execution_event(report, decision, binding, 5005, 100, 110);
  CHECK(converted && converted->type == live::OrderEventType::Canceled);
  report.type = oms::ReportType::SessionConnected;
  CHECK(!oms::live_pipeline::make_execution_event(report, decision, binding, 5006, 100, 110));

  std::strcpy(decision.reason, "risk limit");
  decision.approved = 0;
  event = oms::live_pipeline::make_risk_rejection_event(decision, 6000);
  CHECK(event.type == live::OrderEventType::Rejected && event.callback_mono_ns == 6000);
  CHECK(oms::live_pipeline::fixed_string(event.text) == "risk limit");
}

void test_live_strategy_modes() {
  using oms::live_pipeline::LiveOrderDirection;
  using oms::live_pipeline::LiveStrategy;
  using oms::live_pipeline::LiveStrategyConfig;
  using oms::live_pipeline::LiveStrategyMode;

  live::NormalizedTick tick{};
  tick.tick_id = 1;
  tick.instrument_sequence = 1;
  tick.published_mono_ns = 1000;
  tick.last_price = 3500;
  tick.bid_price = 3499;
  tick.ask_price = 3501;
  tick.lower_limit = 3400;
  tick.upper_limit = 3600;
  std::strcpy(tick.instrument, "rb2705");
  std::strcpy(tick.exchange, "SHFE");

  live::OrderEvent snapshot{};
  snapshot.type = live::OrderEventType::PositionSnapshot;
  std::strcpy(snapshot.instrument, "rb2705");

  LiveStrategyConfig aggressive;
  aggressive.mode = LiveStrategyMode::Aggressive;
  aggressive.max_orders = 0;
  aggressive.price_offset_ticks = 1;
  LiveStrategy buy_strategy(aggressive);
  CHECK(!buy_strategy.on_tick(tick, 1001, 1002));
  buy_strategy.on_event(snapshot);
  auto first = buy_strategy.on_tick(tick, 1001, 1002);
  CHECK(first && first->side == live::Side::Buy && first->price == 3502 &&
        first->time_in_force == live::TimeInForce::IOC);
  buy_strategy.commit(*first);
  tick.tick_id = 2;
  tick.instrument_sequence = 2;
  auto second = buy_strategy.on_tick(tick, 1003, 1004);
  CHECK(second && second->order_id == 2 && second->tick_id == 2);
  buy_strategy.commit(*second);

  aggressive.direction = LiveOrderDirection::Alternate;
  aggressive.price_offset_ticks = 0;
  LiveStrategy alternate(aggressive);
  alternate.on_event(snapshot);
  tick.tick_id = 3;
  auto buy = alternate.on_tick(tick, 1005, 1006);
  CHECK(buy && buy->side == live::Side::Buy && buy->price == 3501);
  alternate.commit(*buy);
  tick.tick_id = 4;
  auto sell = alternate.on_tick(tick, 1007, 1008);
  CHECK(sell && sell->side == live::Side::Sell && sell->price == 3499);
  alternate.commit(*sell);

  LiveStrategy fallback(aggressive);
  fallback.on_event(snapshot);
  tick.ask_price = std::numeric_limits<double>::infinity();
  auto fallback_order = fallback.on_tick(tick, 1009, 1010);
  CHECK(fallback_order && fallback_order->price == 3600);

  LiveStrategyConfig limited;
  limited.mode = LiveStrategyMode::Aggressive;
  limited.max_orders = 1;
  LiveStrategy one_order(limited);
  one_order.on_event(snapshot);
  tick.ask_price = 3501;
  first = one_order.on_tick(tick, 1011, 1012);
  CHECK(first);
  one_order.commit(*first);
  CHECK(!one_order.on_tick(tick, 1013, 1014));

  LiveStrategyConfig grid;
  grid.mode = LiveStrategyMode::Grid;
  grid.max_orders = 0;
  grid.grid_step_ticks = 10;
  LiveStrategy grid_strategy(grid);
  grid_strategy.on_event(snapshot);
  tick.tick_id = 1;
  tick.last_price = 3500;
  CHECK(!grid_strategy.on_tick(tick, 1015, 1016));
  tick.tick_id = 2;
  tick.last_price = 3490;
  tick.ask_price = 3491;
  auto grid_buy = grid_strategy.on_tick(tick, 1017, 1018);
  CHECK(grid_buy && grid_buy->side == live::Side::Buy && grid_buy->price == 3491);
  grid_strategy.commit(*grid_buy);
  tick.tick_id = 3;
  tick.last_price = 3510;
  tick.bid_price = 3509;
  auto grid_sell = grid_strategy.on_tick(tick, 1019, 1020);
  CHECK(grid_sell && grid_sell->side == live::Side::Sell && grid_sell->price == 3509);
}

}  // namespace

int main() {
  test_live_risk();
  test_price_and_order_conversion();
  test_event_conversion();
  test_live_strategy_modes();
  return finish("live_pipeline_tests");
}
