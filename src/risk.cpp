#include "oms/risk.h"

#include "oms/pnl.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

// Builds the account/instrument lookup key into a reused buffer so the
// pre-trade hot path performs no heap allocation after the first call.
std::string_view reusable_scope_key(std::string_view account_id,
                                    std::string_view instrument_id) {
  thread_local std::string key;
  key.clear();
  key.reserve(account_id.size() + instrument_id.size() + 1);
  key.append(account_id);
  key.push_back('\x1f');
  key.append(instrument_id);
  return key;
}

RiskPlan rejected(const NewOrderCommand& command, RiskReason reason, Money notional = 0) {
  RiskPlan plan;
  plan.command = command;
  plan.result = Result{ErrorCode::RiskRejected, reason, false, to_string(reason)};
  plan.notional = notional;
  return plan;
}

bool fits_money(WideInteger value) {
  return value >= std::numeric_limits<Money>::min() && value <= std::numeric_limits<Money>::max();
}

bool crosses(const NewOrderCommand& incoming, const Order& resting) {
  if (incoming.side == resting.command.side || resting.cumulative_quantity >= resting.command.quantity) {
    return false;
  }
  if (incoming.price_type == OrderPriceType::Counterparty ||
      resting.command.price_type == OrderPriceType::Counterparty) {
    return true;
  }
  return incoming.side == Side::Buy ? incoming.price >= resting.command.price
                                    : incoming.price <= resting.command.price;
}

bool limit_order_quantity(const RiskLimit& limit, Quantity quantity) {
  return limit.max_order_quantity > 0 && quantity > limit.max_order_quantity;
}

bool limit_order_notional(const RiskLimit& limit, Money notional) {
  return limit.max_order_notional > 0 && notional > limit.max_order_notional;
}

struct Exposure {
  WideInteger long_min;
  WideInteger long_max;
  WideInteger short_min;
  WideInteger short_max;
};

Exposure exposure_after(const NewOrderCommand& command, const OmsState& state,
                        const Position* position) {
  const Position empty;
  const Position& current = position == nullptr ? empty : *position;
  const auto aggregate_it = state.exposure.find(scope_key(command.account_id, command.instrument_id));
  PositionAggregate aggregate;
  if (aggregate_it != state.exposure.end()) {
    aggregate = aggregate_it->second;
  }
  WideInteger open_long = aggregate.pending_open_long;
  WideInteger open_short = aggregate.pending_open_short;
  WideInteger close_long = aggregate.pending_close_long;
  WideInteger close_short = aggregate.pending_close_short;
  if (command.offset == Offset::Open) {
    if (command.side == Side::Buy) {
      open_long += command.quantity;
    } else {
      open_short += command.quantity;
    }
  } else if (command.side == Side::Sell) {
    close_long += command.quantity;
  } else {
    close_short += command.quantity;
  }
  const WideInteger current_long = current.long_quantity();
  const WideInteger current_short = current.short_quantity();
  return {std::max<WideInteger>(0, current_long - close_long), current_long + open_long,
          std::max<WideInteger>(0, current_short - close_short), current_short + open_short};
}

RiskReason position_limit(const RiskLimit& limit, const Exposure& exposure) {
  const WideInteger net_min = exposure.long_min - exposure.short_max;
  const WideInteger net_max = exposure.long_max - exposure.short_min;
  const WideInteger gross_max = exposure.long_max + exposure.short_max;
  if ((limit.max_net_position > 0 &&
       std::max(net_min < 0 ? -net_min : net_min, net_max < 0 ? -net_max : net_max) >
           limit.max_net_position) ||
      (limit.max_gross_position > 0 && gross_max > limit.max_gross_position) ||
      (limit.max_long_position > 0 && exposure.long_max > limit.max_long_position) ||
      (limit.max_short_position > 0 && exposure.short_max > limit.max_short_position)) {
    return RiskReason::PositionLimit;
  }
  return RiskReason::None;
}

RiskReason turnover_limit(const RiskLimit& limit, const TurnoverUsage* usage, Money notional) {
  if (limit.max_daily_turnover <= 0) {
    return RiskReason::None;
  }
  const WideInteger projected = (usage == nullptr ? WideInteger{0} : usage->actual) +
                                (usage == nullptr ? WideInteger{0} : usage->reserved) + notional;
  return projected > limit.max_daily_turnover ? RiskReason::DailyTurnoverLimit : RiskReason::None;
}

const TurnoverUsage* find_usage(const std::map<std::string, TurnoverUsage, std::less<>>& usages,
                                const std::string& key) {
  const auto found = usages.find(key);
  return found == usages.end() ? nullptr : &found->second;
}

RiskReason check_layer(const RiskLimit& limit, const NewOrderCommand& command, Money notional,
                       const Exposure& exposure, const TurnoverUsage* usage) {
  if (limit_order_quantity(limit, command.quantity)) {
    return RiskReason::QuantityLimit;
  }
  if (limit_order_notional(limit, notional)) {
    return RiskReason::NotionalLimit;
  }
  if (const RiskReason reason = turnover_limit(limit, usage, notional); reason != RiskReason::None) {
    return reason;
  }
  return position_limit(limit, exposure);
}

struct PortfolioExposure {
  WideInteger gross{0};
  WideInteger net{0};
};

PortfolioExposure portfolio_exposure(const NewOrderCommand& command, const OmsState& state,
                                     const std::map<std::string, Instrument, std::less<>>& instruments) {
  PortfolioExposure result;
  for (const auto& [instrument_id, instrument] : instruments) {
    const auto position_it = state.account.positions.find(instrument_id);
    WideInteger long_quantity = 0;
    WideInteger short_quantity = 0;
    if (position_it != state.account.positions.end()) {
      long_quantity = position_it->second.long_quantity();
      short_quantity = position_it->second.short_quantity();
    }
    const auto aggregate_it =
        state.exposure.find(scope_key(command.account_id, instrument_id));
    if (aggregate_it != state.exposure.end()) {
      long_quantity += aggregate_it->second.pending_open_long;
      short_quantity += aggregate_it->second.pending_open_short;
    }
    if (command.instrument_id == instrument_id && command.offset == Offset::Open) {
      if (command.side == Side::Buy) {
        long_quantity += command.quantity;
      } else {
        short_quantity += command.quantity;
      }
    }
    Price mark = instrument.reference_price;
    const auto market = state.markets.find(instrument_id);
    if (market != state.markets.end() && market->second.last_price > 0) {
      mark = market->second.last_price;
    }
    if (mark <= 0) {
      continue;
    }
    const WideInteger multiple = instrument.volume_multiple > 0 ? instrument.volume_multiple : 1;
    result.gross += (long_quantity + short_quantity) * mark * multiple;
    result.net += (long_quantity - short_quantity) * mark * multiple;
  }
  return result;
}

}  // namespace

RiskEngine::RiskEngine(std::map<std::string, Instrument, std::less<>> instruments,
                       RiskConfig config)
    : instruments_(std::move(instruments)), config_(std::move(config)) {}

RiskEngine RiskEngine::with_config(RiskConfig config) const {
  return RiskEngine(instruments_, std::move(config));
}

const Instrument* RiskEngine::find_instrument(std::string_view instrument_id) const {
  const auto found = instruments_.find(instrument_id);
  return found == instruments_.end() ? nullptr : &found->second;
}

RiskPlan RiskEngine::check_new(const NewOrderCommand& command, const OmsState& state) const {
  const auto reject = [&command](RiskReason reason, Money notional = 0) {
    return rejected(command, reason, notional);
  };
  if (command.command_id.empty() || command.order_id.empty() || command.instrument_id.empty() ||
      (command.side != Side::Buy && command.side != Side::Sell) || command.price <= 0 ||
      command.quantity <= 0 || command.timestamp_ns < 0 ||
      (command.offset != Offset::Open && command.offset != Offset::CloseToday &&
       command.offset != Offset::CloseYesterday) ||
      (command.time_in_force != TimeInForce::GFD && command.time_in_force != TimeInForce::IOC) ||
      (command.price_type != OrderPriceType::Limit && command.price_type != OrderPriceType::Counterparty)) {
    return reject(command.offset == Offset::Close ? RiskReason::PositionBucket : RiskReason::InvalidField);
  }
  if (state.kill_switch.global || (!command.account_id.empty() &&
                                   state.kill_switch.accounts.contains(command.account_id)) ||
      (!command.strategy_id.empty() && state.kill_switch.strategies.contains(command.strategy_id))) {
    return reject(RiskReason::KillSwitch);
  }
  if (config_.max_daily_loss > 0 && command.offset == Offset::Open) {
    const PnlSnapshot pnl = compute_pnl(state.trades, state.markets, instruments_);
    if (pnl.total() <= -config_.max_daily_loss) {
      return reject(RiskReason::DailyLossLimit);
    }
  }
  if (config_.require_complete_limits &&
      (command.owner_id.empty() || command.account_id.empty() || command.strategy_id.empty() ||
       config_.max_order_quantity <= 0 || config_.max_order_notional <= 0 ||
       !config_.account_limits.contains(command.account_id) ||
       !config_.strategy_limits.contains(command.strategy_id) ||
       !config_.instrument_limits.contains(command.instrument_id))) {
    return reject(RiskReason::Configuration);
  }
  if (config_.require_complete_limits) {
    for (std::string_view name : {"instruments", "margin", "fee", "funds", "positions", "orders", "trades"}) {
      const auto health = state.snapshot_health.find(name);
      if (health == state.snapshot_health.end() || health->second != QueryStatus::Complete) {
        return reject(RiskReason::SnapshotIncomplete);
      }
    }
  }

  const Instrument* instrument = find_instrument(command.instrument_id);
  if (instrument == nullptr) {
    return reject(RiskReason::UnknownInstrument);
  }
  if (instrument->tick_size <= 0 || instrument->lot_size <= 0 || instrument->volume_multiple <= 0 ||
      instrument->margin_rate_scale <= 0 || instrument->long_margin_rate < 0 ||
      instrument->short_margin_rate < 0 || instrument->open_fee < 0 || instrument->close_fee < 0 ||
      instrument->close_today_fee < 0 || instrument->close_yesterday_fee < 0 ||
      instrument->open_fee_rate < 0 || instrument->close_fee_rate < 0 ||
      instrument->close_today_fee_rate < 0 || instrument->close_yesterday_fee_rate < 0 ||
      instrument->fee_rate_scale <= 0) {
    return reject(RiskReason::InvalidField);
  }
  if (command.price % instrument->tick_size != 0) {
    return reject(RiskReason::InvalidTick);
  }
  if (command.quantity % instrument->lot_size != 0) {
    return reject(RiskReason::InvalidLot);
  }

  const std::string_view market_id =
      command.market_instrument_id.empty() ? std::string_view(command.instrument_id)
                                           : std::string_view(command.market_instrument_id);
  const auto market_it = state.markets.find(market_id);
  const bool market_required = config_.require_market || instrument->require_market;
  if (market_required && market_it == state.markets.end()) {
    return reject(RiskReason::MissingMarket);
  }
  Price lower_limit = instrument->lower_limit;
  Price upper_limit = instrument->upper_limit;
  Price reference_price = instrument->reference_price;
  if (market_it != state.markets.end()) {
    const MarketSnapshot& market = market_it->second;
    if (market.replay && !config_.allow_replay_market) {
      return reject(RiskReason::ReplayMarket);
    }
    const TimeNs max_age = instrument->market_max_age_ns > 0 ? instrument->market_max_age_ns
                                                             : config_.market_max_age_ns;
    if (market.receive_time_ns <= 0 || market.receive_time_ns > command.timestamp_ns ||
        (max_age > 0 && static_cast<WideInteger>(command.timestamp_ns) - market.receive_time_ns > max_age)) {
      return reject(RiskReason::StaleMarket);
    }
    if (market.last_price <= 0 || market.bid_price <= 0 || market.ask_price <= 0 ||
        market.bid_price > market.ask_price) {
      return reject(RiskReason::MissingMarket);
    }
    lower_limit = market.lower_limit > 0 ? market.lower_limit : lower_limit;
    upper_limit = market.upper_limit > 0 ? market.upper_limit : upper_limit;
    reference_price = market.last_price;
  } else if (config_.market_max_age_ns > 0 || instrument->market_max_age_ns > 0) {
    return reject(RiskReason::MissingMarket);
  }
  if (command.price < lower_limit || (upper_limit > 0 && command.price > upper_limit)) {
    return reject(RiskReason::PriceBand);
  }
  if (reference_price > 0 && instrument->max_deviation_ticks > 0) {
    const WideInteger distance = command.price > reference_price
                                     ? static_cast<WideInteger>(command.price) - reference_price
                                     : static_cast<WideInteger>(reference_price) - command.price;
    if (distance > static_cast<WideInteger>(instrument->max_deviation_ticks) * instrument->tick_size) {
      return reject(RiskReason::PriceDeviation);
    }
  }

  const WideInteger notional_wide = static_cast<WideInteger>(command.price) * command.quantity *
                                    instrument->volume_multiple;
  if (!fits_money(notional_wide) || notional_wide < 0) {
    return reject(RiskReason::NumericOverflow);
  }
  const Money notional = static_cast<Money>(notional_wide);
  if ((config_.max_order_quantity > 0 && command.quantity > config_.max_order_quantity)) {
    return reject(RiskReason::QuantityLimit, notional);
  }
  if (config_.max_order_notional > 0 && notional > config_.max_order_notional) {
    return reject(RiskReason::NotionalLimit, notional);
  }

  if (config_.max_orders_per_window > 0) {
    std::size_t count = 0;
    for (auto it = state.rate_timestamps.rbegin(); it != state.rate_timestamps.rend(); ++it) {
      const WideInteger elapsed = static_cast<WideInteger>(command.timestamp_ns) - *it;
      if (elapsed < 0) {
        return reject(RiskReason::InvalidField, notional);
      }
      if (elapsed >= config_.rate_window_ns) {
        break;
      }
      ++count;
    }
    if (count >= config_.max_orders_per_window) {
      return reject(RiskReason::OrderRate, notional);
    }
  }

  if (config_.outcome_window_ns > 0) {
    std::size_t orders = 0;
    std::size_t cancels = 0;
    std::size_t rejects = 0;
    for (auto it = state.outcomes.rbegin(); it != state.outcomes.rend(); ++it) {
      const WideInteger elapsed = static_cast<WideInteger>(command.timestamp_ns) - it->timestamp_ns;
      if (elapsed < 0 || elapsed >= config_.outcome_window_ns) {
        if (elapsed >= config_.outcome_window_ns) {
          break;
        }
        continue;
      }
      if ((!command.account_id.empty() && it->account_id != command.account_id) ||
          (!command.strategy_id.empty() && it->strategy_id != command.strategy_id)) {
        continue;
      }
      if (it->new_order) {
        ++orders;
      }
      if (it->cancel) {
        ++cancels;
      }
      if (it->rejected) {
        ++rejects;
      }
    }
    if (config_.max_cancel_rate_ppm > 0 && orders >= config_.cancel_min_samples &&
        static_cast<WideInteger>(cancels) * 1000000 >
            static_cast<WideInteger>(orders) * config_.max_cancel_rate_ppm) {
      return reject(RiskReason::CancelRate, notional);
    }
    if (config_.max_reject_rate_ppm > 0 && orders >= config_.reject_min_samples &&
        static_cast<WideInteger>(rejects) * 1000000 >
            static_cast<WideInteger>(orders) * config_.max_reject_rate_ppm) {
      return reject(RiskReason::RejectRate, notional);
    }
  }

  if (config_.max_portfolio_gross_notional > 0 || config_.max_portfolio_net_notional > 0) {
    const PortfolioExposure exposure = portfolio_exposure(command, state, instruments_);
    if (config_.max_portfolio_gross_notional > 0 &&
        exposure.gross > config_.max_portfolio_gross_notional) {
      return reject(RiskReason::PortfolioGross, notional);
    }
    const WideInteger absolute_net = exposure.net >= 0 ? exposure.net : -exposure.net;
    if (config_.max_portfolio_net_notional > 0 &&
        absolute_net > config_.max_portfolio_net_notional) {
      return reject(RiskReason::PortfolioNet, notional);
    }
  }

  const std::string_view active_key =
      reusable_scope_key(command.account_id, command.instrument_id);
  const auto exposure_it = state.exposure.find(active_key);
  const bool has_opposite = exposure_it != state.exposure.end() &&
                            (command.side == Side::Buy ? exposure_it->second.active_sell > 0
                                                       : exposure_it->second.active_buy > 0);
  const auto active_it = state.active_orders.find(active_key);
  if (has_opposite) {
    const auto prices = state.active_prices.find(active_key);
    if (prices != state.active_prices.end()) {
      const ActivePriceIndex& index = prices->second;
      const bool resting_counterparty = command.side == Side::Buy ? index.sell_counterparty > 0
                                                                  : index.buy_counterparty > 0;
      const auto& limits = command.side == Side::Buy ? index.sell_limits : index.buy_limits;
      const bool limit_cross = command.side == Side::Buy
                                   ? !limits.empty() && limits.begin()->first <= command.price
                                   : !limits.empty() && limits.rbegin()->first >= command.price;
      if (resting_counterparty || (command.price_type == OrderPriceType::Counterparty) ||
          limit_cross) {
        return reject(RiskReason::SelfTrade, notional);
      }
    } else if (active_it != state.active_orders.end()) {
      // A manually assembled state has no derived price index; preserve its conservative behavior.
      for (const auto& order_id : active_it->second) {
        const auto order = state.orders.find(order_id);
        if (order != state.orders.end() && order->second.command.account_id == command.account_id &&
            crosses(command, order->second)) {
          return reject(RiskReason::SelfTrade, notional);
        }
      }
    }
  }

  const auto position_it = state.account.positions.find(command.instrument_id);
  const Position* position = position_it == state.account.positions.end() ? nullptr : &position_it->second;
  if (command.offset == Offset::Open && command.side == Side::Sell && !config_.allow_short) {
    return reject(RiskReason::InsufficientPosition, notional);
  }
  if (command.offset != Offset::Open) {
    if (position == nullptr) {
      return reject(RiskReason::InsufficientPosition, notional);
    }
    const PositionBucket& bucket = position->bucket(command.side, command.offset);
    if (bucket.quantity < 0 || bucket.close_reserved < 0 ||
        static_cast<WideInteger>(bucket.quantity) - bucket.close_reserved < command.quantity) {
      return reject(RiskReason::InsufficientPosition, notional);
    }
  }

  const Exposure exposure = exposure_after(command, state, position);
  RiskLimit global;
  global.max_order_quantity = config_.max_order_quantity;
  global.max_order_notional = config_.max_order_notional;
  if (const RiskReason reason = turnover_limit(global, nullptr, 0); reason != RiskReason::None) {
    return reject(reason, notional);
  }
  const auto check = [&](const std::map<std::string, RiskLimit, std::less<>>& limits,
                         const std::string& id,
                         const std::map<std::string, TurnoverUsage, std::less<>>& usages)
      -> std::optional<RiskReason> {
    const auto limit = limits.find(id);
    if (limit == limits.end()) {
      return std::nullopt;
    }
    const RiskReason reason = check_layer(limit->second, command, notional, exposure,
                                          find_usage(usages, id));
    return reason == RiskReason::None ? std::nullopt : std::optional<RiskReason>(reason);
  };
  if (const auto reason = check(config_.owner_limits, command.owner_id, state.owner_turnover)) {
    return reject(*reason, notional);
  }
  if (const auto reason = check(config_.account_limits, command.account_id, state.account_turnover)) {
    return reject(*reason, notional);
  }
  if (const auto reason = check(config_.strategy_limits, command.strategy_id, state.strategy_turnover)) {
    return reject(*reason, notional);
  }
  if (const auto reason = check(config_.instrument_limits, command.instrument_id, state.instrument_turnover)) {
    return reject(*reason, notional);
  }

  RiskPlan plan;
  plan.command = command;
  plan.notional = notional;
  const WideInteger lots = command.quantity / instrument->lot_size;
  if (command.offset == Offset::Open) {
    const std::int64_t rate = command.side == Side::Buy ? instrument->long_margin_rate
                                                        : instrument->short_margin_rate;
    const WideInteger margin = rate == 0
                                   ? notional_wide
                                   : (notional_wide * rate + instrument->margin_rate_scale - 1) /
                                         instrument->margin_rate_scale;
    const WideInteger fee = lots * instrument->open_fee +
                            (notional_wide * instrument->open_fee_rate + instrument->fee_rate_scale - 1) /
                                instrument->fee_rate_scale;
    if (!fits_money(margin) || !fits_money(fee) || !fits_money(margin + fee)) {
      return reject(RiskReason::NumericOverflow, notional);
    }
    plan.margin_reserve = static_cast<Money>(margin);
    plan.fee_reserve = static_cast<Money>(fee);
  } else {
    const Money fee_per_lot = command.offset == Offset::CloseToday
                                  ? instrument->close_today_fee
                                  : instrument->close_yesterday_fee;
    const std::int64_t fee_rate = command.offset == Offset::CloseToday
                                      ? instrument->close_today_fee_rate
                                      : instrument->close_yesterday_fee_rate;
    const WideInteger fee = lots * fee_per_lot +
                            (notional_wide * fee_rate + instrument->fee_rate_scale - 1) /
                                instrument->fee_rate_scale;
    if (!fits_money(fee)) {
      return reject(RiskReason::NumericOverflow, notional);
    }
    plan.fee_reserve = static_cast<Money>(fee);
  }
  const WideInteger reserve = static_cast<WideInteger>(plan.margin_reserve) + plan.fee_reserve;
  if (config_.max_margin_utilization_ppm > 0) {
    const WideInteger projected = static_cast<WideInteger>(state.account.buy_reserved) + reserve;
    const WideInteger base = static_cast<WideInteger>(state.account.cash) + state.account.buy_reserved;
    if (base <= 0 ||
        projected * 1000000 >
            base * static_cast<WideInteger>(config_.max_margin_utilization_ppm)) {
      return reject(RiskReason::MarginUtilization, notional);
    }
  }
  if (!config_.allow_overdraft &&
      static_cast<WideInteger>(state.account.cash) - state.account.buy_reserved < reserve) {
    return reject(RiskReason::InsufficientCash, notional);
  }
  return plan;
}

}  // namespace oms
