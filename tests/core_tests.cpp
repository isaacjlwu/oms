#include "test_common.h"

#include <limits>

namespace {

void idempotency_and_accounting() {
  Fixture fixture;
  const auto command = new_command();
  CHECK(fixture.oms.submit(command).ok());
  CHECK(fixture.gateway.external_new_count() == 1);
  const auto duplicate = fixture.oms.submit(command);
  CHECK(duplicate.ok() && duplicate.duplicate);
  CHECK(fixture.gateway.external_new_count() == 1);
  auto conflict = command;
  conflict.quantity = 11;
  CHECK(fixture.oms.submit(conflict).code == oms::ErrorCode::CommandConflict);
  CHECK(fixture.oms.submit(new_command("c2", "o1")).code == oms::ErrorCode::CommandConflict);
  CHECK(fixture.gateway.external_new_count() == 1);
  fixture.oms.drain_reports();
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
  CHECK(fixture.oms.state().account.buy_reserved == 1000);

  auto partial = trade("t1", "o1", 4, 4, 99);
  CHECK(fixture.oms.apply(partial).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::PartiallyFilled);
  CHECK(fixture.oms.state().account.cash == 99999604);
  CHECK(fixture.oms.state().account.buy_reserved == 600);
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").net_quantity() == 10004);
  CHECK(fixture.oms.state().trades.size() == 1);
  CHECK(fixture.oms.apply(partial).duplicate);
  auto retransmitted = partial;
  retransmitted.poss_dup = true;
  CHECK(fixture.oms.apply(retransmitted).duplicate);
  CHECK(fixture.oms.state().trades.size() == 1);
  auto conflicting = partial;
  conflicting.last_price = 98;
  CHECK(fixture.oms.apply(conflicting).code == oms::ErrorCode::ReportConflict);
  CHECK(fixture.oms.state().account.cash == 99999604);
  CHECK(fixture.oms.apply(report("late", "o1", oms::ReportType::Accepted)).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::PartiallyFilled);

  fixture.gateway.set_auto_cancel(false);
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"k1", "o1", 1002}).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::PendingCancel);
  CHECK(fixture.oms.apply(trade("t2", "o1", 6, 10, 100)).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Filled);
  CHECK(fixture.oms.state().account.cash == 99999004);
  CHECK(fixture.oms.state().account.buy_reserved == 0);
  CHECK(fixture.oms.state().trades.size() == 2);
  CHECK(fixture.oms.apply(partial).duplicate);
  CHECK(fixture.oms.state().trades.size() == 2);
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"k1", "o1", 1002}).duplicate);
  CHECK(fixture.gateway.external_cancel_count() == 1);
  const auto hash = fixture.oms.hash();
  CHECK(fixture.oms.apply(trade("t3", "o1", 1, 11)).code == oms::ErrorCode::InvalidState);
  CHECK(fixture.oms.hash() == hash);
}

void cancel_race_and_late_accept() {
  Fixture fixture;
  fixture.gateway.set_auto_cancel(false);
  CHECK(fixture.oms.submit(new_command()).ok());
  fixture.oms.drain_reports();
  CHECK(fixture.oms.apply(trade("t1", "o1", 3, 3)).ok());
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"k1", "o1", 1002}).ok());
  CHECK(fixture.oms.apply(report("cr1", "o1", oms::ReportType::CancelRejected)).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::PartiallyFilled);
  CHECK(fixture.oms.state().account.buy_reserved == 700);
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"k2", "o1", 1003}).ok());
  CHECK(fixture.oms.apply(report("cx1", "o1", oms::ReportType::Canceled)).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Canceled);
  CHECK(fixture.oms.state().account.buy_reserved == 0);
  CHECK(fixture.oms.apply(report("late", "o1", oms::ReportType::Accepted)).code ==
        oms::ErrorCode::InvalidState);

  Fixture early;
  early.gateway.set_auto_accept(false);
  CHECK(early.oms.submit(new_command()).ok());
  early.oms.drain_reports();
  CHECK(early.oms.apply(trade("early-t", "o1", 2, 2)).ok());
  CHECK(early.oms.find_order("o1")->status == oms::OrderStatus::PartiallyFilled);
  CHECK(early.oms.apply(report("early-a", "o1", oms::ReportType::Accepted)).ok());
  CHECK(early.oms.find_order("o1")->status == oms::OrderStatus::PartiallyFilled);
}

void rejection_and_sell_accounting() {
  Fixture rejected;
  rejected.gateway.set_auto_accept(false);
  CHECK(rejected.oms.submit(new_command()).ok());
  CHECK(rejected.oms.state().account.buy_reserved == 1000);
  CHECK(rejected.oms.apply(report("r1", "o1", oms::ReportType::Rejected)).ok());
  CHECK(rejected.oms.find_order("o1")->status == oms::OrderStatus::Rejected);
  CHECK(rejected.oms.state().account.buy_reserved == 0);
  CHECK(rejected.oms.apply(trade("bad", "o1", 1, 1)).code == oms::ErrorCode::InvalidState);

  Fixture sell;
  sell.gateway.set_auto_cancel(false);
  auto command = new_command("sell-c", "sell-o", 5, 100, oms::Side::Sell);
  command.offset = oms::Offset::CloseYesterday;
  CHECK(sell.oms.submit(command).ok());
  CHECK(sell.oms.state().account.positions.at("IF.TEST").long_yesterday.close_reserved == 5);
  sell.oms.drain_reports();
  auto execution = trade("sell-t", "sell-o", 2, 2, 101);
  execution.leaves_quantity = 3;
  CHECK(sell.oms.apply(execution).ok());
  CHECK(sell.oms.state().account.cash == 100000202);
  CHECK(sell.oms.state().account.positions.at("IF.TEST").net_quantity() == 9998);
  CHECK(sell.oms.state().account.positions.at("IF.TEST").long_yesterday.close_reserved == 3);
  CHECK(sell.oms.submit(oms::CancelOrderCommand{"sell-k", "sell-o", 1002}).ok());
  CHECK(sell.oms.apply(report("sell-x", "sell-o", oms::ReportType::Canceled)).ok());
  CHECK(sell.oms.state().account.positions.at("IF.TEST").long_yesterday.close_reserved == 0);
}

void risk_boundaries() {
  oms::Instrument instrument{"TEST", 10, 5, 1000, 100, 2000, 20};
  oms::RiskConfig config;
  config.max_order_quantity = 100;
  config.max_order_notional = 100000;
  oms::RiskEngine risk({{instrument.id, instrument}}, config);
  oms::OmsState state;
  oms::Account& account = state.account;
  account.cash = 100000;
  account.positions["TEST"].long_yesterday.quantity = 50;

  auto command = oms::NewOrderCommand{"c", "o", "TEST", oms::Side::Buy, 1000, 5, 1000};
  CHECK(risk.check_new(command, state).ok());
  auto invalid = command;
  invalid.order_id.clear();
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::InvalidField);
  invalid = command;
  invalid.side = static_cast<oms::Side>(99);
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::InvalidField);
  invalid = command;
  invalid.instrument_id = "NONE";
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::UnknownInstrument);
  invalid = command;
  invalid.price = 1001;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::InvalidTick);
  invalid = command;
  invalid.quantity = 6;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::InvalidLot);
  invalid = command;
  invalid.price = 2010;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::PriceBand);
  invalid = command;
  invalid.price = 1210;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::PriceDeviation);
  invalid = command;
  invalid.quantity = 105;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::QuantityLimit);
  invalid = command;
  invalid.quantity = 100;
  invalid.price = 1100;
  CHECK(risk.check_new(invalid, state).result.risk == oms::RiskReason::NotionalLimit);
  oms::RiskEngine overflow_risk({{"X", oms::Instrument{"X", 1, 1, 0, 1, 0, 0}}}, {});
  auto overflow = oms::NewOrderCommand{"c", "o", "X", oms::Side::Buy,
                                      std::numeric_limits<oms::Price>::max(), 2, 0};
  CHECK(overflow_risk.check_new(overflow, state).result.risk == oms::RiskReason::NumericOverflow);

  command.price = 1000;
  command.quantity = 100;
  account.cash = 99999;
  CHECK(risk.check_new(command, state).result.risk == oms::RiskReason::InsufficientCash);
  command.side = oms::Side::Sell;
  command.offset = oms::Offset::CloseYesterday;
  command.quantity = 55;
  CHECK(risk.check_new(command, state).result.risk == oms::RiskReason::InsufficientPosition);
  account.positions["TEST"].long_yesterday.close_reserved = 10;
  command.quantity = 45;
  CHECK(risk.check_new(command, state).result.risk == oms::RiskReason::InsufficientPosition);

  oms::RiskConfig rate_config;
  rate_config.max_orders_per_window = 2;
  rate_config.rate_window_ns = 100;
  oms::RiskEngine rate({{instrument.id, instrument}}, rate_config);
  account.cash = 100000000;
  command.side = oms::Side::Buy;
  command.offset = oms::Offset::Open;
  command.quantity = 5;
  command.timestamp_ns = 1000;
  CHECK(rate.check_new(command, state).ok());
  state.rate_timestamps.push_back(command.timestamp_ns);
  command.timestamp_ns = 1050;
  CHECK(rate.check_new(command, state).ok());
  state.rate_timestamps.push_back(command.timestamp_ns);
  command.timestamp_ns = 1099;
  CHECK(rate.check_new(command, state).result.risk == oms::RiskReason::OrderRate);
  command.timestamp_ns = 1100;
  CHECK(rate.check_new(command, state).ok());
}

void gateway_faults_and_backpressure() {
  Fixture fixture;
  fixture.gateway.set_auto_accept(false);
  CHECK(fixture.oms.submit(new_command()).ok());
  fixture.gateway.set_duplicate_reports(true);
  fixture.gateway.emit(report("a1", "o1", oms::ReportType::Accepted));
  CHECK(fixture.oms.drain_reports() == 2);
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
  CHECK(fixture.oms.state().reports.size() == 2);  // SessionConnected + a1.

  fixture.gateway.set_duplicate_reports(false);
  fixture.gateway.set_drop_reports(true);
  fixture.gateway.emit(report("dropped", "o1", oms::ReportType::Canceled));
  CHECK(fixture.oms.drain_reports() == 0);
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
  fixture.gateway.set_drop_reports(false);
  fixture.gateway.schedule(report("delayed", "o1", oms::ReportType::CancelAccepted), 5000);
  fixture.oms.drain_reports();
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
  fixture.gateway.advance(4999);
  fixture.oms.drain_reports();
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
  fixture.gateway.advance(5000);
  fixture.oms.drain_reports();
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::PendingCancel);

  oms::BoundedReportQueue queue(1);
  CHECK(queue.push(report("q1", "o", oms::ReportType::Accepted)));
  CHECK(!queue.push(report("q2", "o", oms::ReportType::Accepted)));
  CHECK(queue.size() == 1);

  Fixture unavailable;
  unavailable.gateway.disconnect();
  unavailable.oms.drain_reports();
  CHECK(unavailable.oms.submit(new_command("down", "down-o")).code ==
        oms::ErrorCode::GatewayUnavailable);
  CHECK(unavailable.oms.state().account.buy_reserved == 0);
  CHECK(unavailable.oms.find_order("down-o")->status == oms::OrderStatus::Rejected);
}

void malformed_inputs_do_not_mutate_state() {
  Fixture fixture;
  CHECK(fixture.oms.submit(new_command()).ok());
  fixture.oms.drain_reports();
  const auto initial_hash = fixture.oms.hash();
  auto invalid_report = report("invalid-type", "o1", oms::ReportType::Accepted);
  invalid_report.type = static_cast<oms::ReportType>(255);
  CHECK(fixture.oms.apply(invalid_report).code == oms::ErrorCode::InvalidReport);
  CHECK(fixture.oms.hash() == initial_hash);
  const auto invalid_cancel = fixture.oms.submit(oms::CancelOrderCommand{"", "o1", 1002});
  CHECK(invalid_cancel.code == oms::ErrorCode::RiskRejected);
  CHECK(invalid_cancel.risk == oms::RiskReason::InvalidField);
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Accepted);
}

void self_trade_and_incremental_position_limits() {
  Fixture crossing;
  crossing.gateway.set_auto_accept(false);
  CHECK(crossing.oms.submit(new_command("buy", "buy-o", 10, 100)).ok());
  auto sell = new_command("sell", "sell-o", 1, 100, oms::Side::Sell);
  sell.offset = oms::Offset::CloseYesterday;
  CHECK(crossing.oms.submit(sell).risk == oms::RiskReason::SelfTrade);
  sell.command_id = "sell-noncross";
  sell.order_id = "sell-noncross-o";
  sell.price = 101;
  CHECK(crossing.oms.submit(sell).ok());
  auto counterparty = new_command("sell-any", "sell-any-o", 1, 110, oms::Side::Sell);
  counterparty.offset = oms::Offset::CloseYesterday;
  counterparty.price_type = oms::OrderPriceType::Counterparty;
  CHECK(crossing.oms.submit(counterparty).risk == oms::RiskReason::SelfTrade);
  const auto& prices = crossing.oms.state().active_prices.at("account\x1f" "IF.TEST");
  CHECK(prices.buy_limits.at(100) == 1);
  CHECK(prices.sell_limits.at(101) == 1);

  Fixture resting_counterparty;
  resting_counterparty.gateway.set_auto_accept(false);
  auto resting_any = new_command("resting-any", "resting-any-o");
  resting_any.price_type = oms::OrderPriceType::Counterparty;
  CHECK(resting_counterparty.oms.submit(resting_any).ok());
  auto noncross = new_command("noncross-any", "noncross-any-o", 1, 101, oms::Side::Sell);
  noncross.offset = oms::Offset::CloseYesterday;
  CHECK(resting_counterparty.oms.submit(noncross).risk == oms::RiskReason::SelfTrade);
  CHECK(resting_counterparty.oms.submit(
            oms::CancelOrderCommand{"resting-any-k", resting_any.order_id, 1001})
            .ok());
  CHECK(resting_counterparty.oms
            .apply(report("resting-any-x", resting_any.order_id, oms::ReportType::Canceled))
            .ok());
  CHECK(resting_counterparty.oms.state().active_prices.empty());
  noncross.command_id = "noncross-after-cancel";
  noncross.order_id = "noncross-after-cancel-o";
  CHECK(resting_counterparty.oms.submit(noncross).ok());

  oms::RiskConfig limits = test_risk_config();
  limits.instrument_limits["IF.TEST"].max_long_position = 10005;
  Fixture position(limits);
  position.gateway.set_auto_accept(false);
  CHECK(position.oms.submit(new_command("p1", "p1-o", 5)).ok());
  CHECK(position.oms.submit(new_command("p2", "p2-o", 1)).risk == oms::RiskReason::PositionLimit);
  CHECK(position.oms.submit(oms::CancelOrderCommand{"p1-k", "p1-o", 1001}).ok());
  CHECK(position.oms.apply(report("p1-x", "p1-o", oms::ReportType::Canceled)).ok());
  CHECK(position.oms.submit(new_command("p3", "p3-o", 1)).ok());

  oms::RiskConfig layers = test_risk_config();
  layers.owner_limits["owner"].max_order_quantity = 5;
  layers.account_limits["account"].max_order_notional = 450;
  layers.strategy_limits["strategy"].max_daily_turnover = 1000;
  layers.instrument_limits["IF.TEST"].max_gross_position = 10010;
  Fixture layered(layers);
  layered.gateway.set_auto_accept(false);
  CHECK(layered.oms.submit(new_command("layer-q", "layer-q-o", 6)).risk ==
        oms::RiskReason::QuantityLimit);
  CHECK(layered.oms.submit(new_command("layer-n", "layer-n-o", 5)).risk ==
        oms::RiskReason::NotionalLimit);
  CHECK(layered.oms.submit(new_command("layer-1", "layer-1-o", 4)).ok());
  CHECK(layered.oms.submit(new_command("layer-2", "layer-2-o", 7)).risk ==
        oms::RiskReason::QuantityLimit);
}

void futures_buckets_margin_fees_and_turnover() {
  oms::Instrument instrument = test_instrument();
  instrument.volume_multiple = 10;
  instrument.long_margin_rate = 100000;
  instrument.short_margin_rate = 120000;
  instrument.open_fee = 2;
  instrument.close_today_fee = 4;
  instrument.close_yesterday_fee = 3;
  oms::RiskConfig config = test_risk_config();
  config.instrument_limits["IF.TEST"].max_daily_turnover = 10000;
  Fixture fixture(config, test_account(), instrument);
  fixture.gateway.set_auto_accept(false);
  fixture.gateway.set_auto_cancel(false);
  CHECK(fixture.oms.submit(new_command()).ok());
  CHECK(fixture.oms.find_order("o1")->buy_reserved == 1020);
  CHECK(fixture.oms.find_order("o1")->margin_reserved == 1000);
  CHECK(fixture.oms.find_order("o1")->fee_reserved == 20);
  CHECK(fixture.oms.state().daily_turnover.reserved == 10000);
  CHECK(fixture.oms.submit(new_command("turnover", "turnover-o", 1)).risk ==
        oms::RiskReason::DailyTurnoverLimit);

  auto execution = trade("futures-t1", "o1", 4, 4, 99);
  execution.trade_id = "broker-trade-1";
  CHECK(fixture.oms.apply(execution).ok());
  CHECK(fixture.oms.state().account.cash == 99999596);
  CHECK(fixture.oms.state().account.buy_reserved == 612);
  CHECK(fixture.oms.state().daily_turnover.actual == 3960);
  CHECK(fixture.oms.state().daily_turnover.reserved == 6000);
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").long_today.quantity == 4);
  CHECK(fixture.oms.state().exposure.at("account\x1f" "IF.TEST").pending_open_long == 6);

  auto duplicate = execution;
  duplicate.report_id = "different-report";
  CHECK(fixture.oms.apply(duplicate).duplicate);
  CHECK(fixture.oms.state().trades.size() == 1);
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"futures-k", "o1", 1002}).ok());
  CHECK(fixture.oms.apply(report("futures-x", "o1", oms::ReportType::Canceled)).ok());
  CHECK(fixture.oms.state().account.buy_reserved == 0);
  CHECK(fixture.oms.state().daily_turnover.reserved == 0);

  auto wrong_bucket = new_command("close-today", "close-today-o", 5, 100, oms::Side::Sell);
  wrong_bucket.offset = oms::Offset::CloseToday;
  CHECK(fixture.oms.submit(wrong_bucket).risk == oms::RiskReason::InsufficientPosition);
  auto close = new_command("close-yesterday", "close-yesterday-o", 5, 100, oms::Side::Sell);
  close.offset = oms::Offset::CloseYesterday;
  CHECK(fixture.oms.submit(close).ok());
  CHECK(fixture.oms.find_order(close.order_id)->buy_reserved == 15);
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").long_yesterday.close_reserved == 5);
  auto close_trade = trade("close-t", close.order_id, 2, 2, 101);
  close_trade.leaves_quantity = 3;
  CHECK(fixture.oms.apply(close_trade).ok());
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").long_yesterday.quantity == 9998);
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").long_yesterday.close_reserved == 3);
  CHECK(fixture.oms.state().account.cash == 99999792);

  oms::Instrument rated = instrument;
  rated.open_fee = 0;
  rated.open_fee_rate = 10000;
  Fixture rated_fixture(config, test_account(), rated);
  rated_fixture.gateway.set_auto_accept(false);
  CHECK(rated_fixture.oms.submit(new_command()).ok());
  CHECK(rated_fixture.oms.find_order("o1")->margin_reserved == 1000);
  CHECK(rated_fixture.oms.find_order("o1")->fee_reserved == 100);
  CHECK(rated_fixture.oms.find_order("o1")->buy_reserved == 1100);
}

void outcome_limits_kill_switch_and_market() {
  oms::RiskConfig cancel_config = test_risk_config();
  cancel_config.cancel_min_samples = 1;
  cancel_config.max_cancel_rate_ppm = 500000;
  cancel_config.outcome_window_ns = 10000;
  Fixture cancel(cancel_config);
  cancel.gateway.set_auto_accept(false);
  cancel.gateway.set_auto_cancel(false);
  CHECK(cancel.oms.submit(new_command()).ok());
  CHECK(cancel.oms.submit(oms::CancelOrderCommand{"cancel", "o1", 1001}).ok());
  CHECK(cancel.oms.state().kill_switch.strategies.contains("strategy"));
  CHECK(cancel.oms.submit(new_command("blocked", "blocked-o")).risk == oms::RiskReason::KillSwitch);
  CHECK(cancel.oms.apply(report("cancel-x", "o1", oms::ReportType::Canceled)).ok());

  oms::RiskConfig reject_config = test_risk_config();
  reject_config.reject_min_samples = 1;
  reject_config.max_reject_rate_ppm = 0;
  reject_config.max_reject_rate_ppm = 1;
  reject_config.outcome_window_ns = 10000;
  Fixture reject(reject_config);
  reject.gateway.set_auto_accept(false);
  CHECK(reject.oms.submit(new_command()).ok());
  CHECK(reject.oms.apply(report("reject", "o1", oms::ReportType::Rejected)).ok());
  CHECK(reject.oms.state().kill_switch.strategies.contains("strategy"));

  oms::RiskConfig market_config = test_risk_config();
  market_config.require_market = true;
  market_config.market_max_age_ns = 100;
  Fixture market(market_config);
  CHECK(market.oms.submit(new_command()).risk == oms::RiskReason::MissingMarket);
  oms::MarketSnapshot quote;
  quote.instrument_id = "IF.TEST";
  quote.last_price = 100;
  quote.bid_price = 99;
  quote.ask_price = 101;
  quote.bid_quantity = 10;
  quote.ask_quantity = 10;
  quote.receive_time_ns = 950;
  quote.sequence = 1;
  CHECK(market.oms.apply(quote).ok());
  CHECK(market.oms.submit(new_command("market-ok", "market-ok-o")).ok());
  auto stale_command = new_command("stale", "stale-o");
  stale_command.timestamp_ns = 1051;
  CHECK(market.oms.submit(stale_command).risk == oms::RiskReason::StaleMarket);

  Fixture sequence(market_config);
  CHECK(sequence.oms.apply(quote).ok());
  CHECK(sequence.oms.apply(quote).code == oms::ErrorCode::MarketError);
  CHECK(sequence.oms.state().kill_switch.global);
  CHECK(sequence.oms.submit(new_command()).risk == oms::RiskReason::KillSwitch);

  Fixture replay;
  auto replay_quote = quote;
  replay_quote.replay = true;
  CHECK(replay.oms.apply(replay_quote).code == oms::ErrorCode::MarketError);
  oms::RiskConfig replay_config = test_risk_config();
  replay_config.allow_replay_market = true;
  replay_config.require_market = true;
  Fixture replay_allowed(replay_config);
  CHECK(replay_allowed.oms.apply(replay_quote).ok());
  CHECK(replay_allowed.oms.submit(new_command()).ok());
}

void late_ioc_trades_after_cancel() {
  Fixture fixture;
  fixture.gateway.set_auto_accept(false);
  fixture.gateway.set_auto_cancel(false);
  auto command = new_command();
  command.time_in_force = oms::TimeInForce::IOC;
  CHECK(fixture.oms.submit(command).ok());
  CHECK(fixture.oms.apply(report("ioc-accepted", "o1", oms::ReportType::Accepted)).ok());
  CHECK(fixture.oms.submit(oms::CancelOrderCommand{"ioc-cancel", "o1", 1001}).ok());
  CHECK(fixture.oms.apply(report("ioc-canceled", "o1", oms::ReportType::Canceled)).ok());
  CHECK(fixture.oms.state().account.buy_reserved == 0);
  CHECK(fixture.oms.state().exposure.at("account\x1f" "IF.TEST").pending_open_long == 0);

  auto first = trade("ioc-trade-1", "o1", 4, 4, 99);
  first.trade_id = "ioc-match-1";
  CHECK(fixture.oms.apply(first).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Canceled);
  CHECK(fixture.oms.find_order("o1")->cumulative_quantity == 4);
  CHECK(fixture.oms.state().account.cash == 99999604);
  CHECK(fixture.oms.state().account.buy_reserved == 0);
  CHECK(fixture.oms.state().daily_turnover.actual == 396);
  CHECK(fixture.oms.state().daily_turnover.reserved == 0);

  auto second = trade("ioc-trade-2", "o1", 6, 6, 99);
  second.cumulative_quantity = 10;
  second.leaves_quantity = 0;
  second.trade_id = "ioc-match-2";
  CHECK(fixture.oms.apply(second).ok());
  CHECK(fixture.oms.find_order("o1")->status == oms::OrderStatus::Filled);
  CHECK(fixture.oms.state().account.cash == 99999010);
  CHECK(fixture.oms.state().account.positions.at("IF.TEST").long_today.quantity == 10);
  CHECK(fixture.oms.state().exposure.at("account\x1f" "IF.TEST").pending_open_long == 0);
}

}  // namespace

int main() {
  idempotency_and_accounting();
  cancel_race_and_late_accept();
  rejection_and_sell_accounting();
  risk_boundaries();
  gateway_faults_and_backpressure();
  malformed_inputs_do_not_mutate_state();
  self_trade_and_incremental_position_limits();
  futures_buckets_margin_fees_and_turnover();
  outcome_limits_kill_switch_and_market();
  late_ioc_trades_after_cancel();
  return finish("core_tests");
}
