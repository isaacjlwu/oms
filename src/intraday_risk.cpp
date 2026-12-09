#include "oms/intraday_risk.h"

#include "oms/oms.h"
#include "oms/pnl.h"

#include <algorithm>
#include <limits>
#include <string_view>
#include <utility>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

constexpr std::uint32_t kPpmScale = 1000000;

Money clamp_money(WideInteger value) {
  if (value > std::numeric_limits<Money>::max()) {
    return std::numeric_limits<Money>::max();
  }
  if (value < std::numeric_limits<Money>::min()) {
    return std::numeric_limits<Money>::min();
  }
  return static_cast<Money>(value);
}

Money add_money(Money left, Money right) {
  return clamp_money(static_cast<WideInteger>(left) + right);
}

Quantity magnitude(Quantity value) { return value >= 0 ? value : -value; }

}  // namespace

IntradayRiskMonitor::IntradayRiskMonitor(Oms& oms,
                                         std::map<std::string, Instrument, std::less<>> instruments,
                                         IntradayRiskConfig config)
    : oms_(oms), instruments_(std::move(instruments)), config_(std::move(config)) {}

IntradayMetrics IntradayRiskMonitor::evaluate(TimeNs now_ns) {
  const OmsState& state = oms_.state();
  IntradayMetrics metrics;

  const PnlSnapshot pnl = compute_pnl(state.trades, state.markets, instruments_);
  metrics.realized_pnl = pnl.realized;
  metrics.unrealized_pnl = pnl.unrealized;

  metrics.daily_pnl = add_money(metrics.realized_pnl, metrics.unrealized_pnl);
  if (!initialized_) {
    initial_equity_ = add_money(state.account.cash, state.account.margin_reserved);
    peak_equity_ = initial_equity_;
    initialized_ = true;
  }
  metrics.equity = add_money(initial_equity_, metrics.daily_pnl);
  peak_equity_ = std::max(peak_equity_, metrics.equity);
  metrics.peak_equity = peak_equity_;
  metrics.drawdown = peak_equity_ > metrics.equity ? add_money(peak_equity_, -metrics.equity) : 0;

  WideInteger net_notional = 0;
  for (const auto& [instrument_id, position] : state.account.positions) {
    const Quantity net = position.long_quantity() - position.short_quantity();
    const Quantity gross = magnitude(net);
    metrics.gross_lots = static_cast<Quantity>(
        static_cast<WideInteger>(metrics.gross_lots) + gross);
    const auto market = state.markets.find(instrument_id);
    if (market == state.markets.end() || market->second.last_price <= 0 || gross == 0) {
      continue;
    }
    Quantity multiple = 1;
    const auto instrument = instruments_.find(instrument_id);
    if (instrument != instruments_.end() && instrument->second.volume_multiple > 0) {
      multiple = instrument->second.volume_multiple;
    }
    const WideInteger notional =
        static_cast<WideInteger>(gross) * market->second.last_price * multiple;
    metrics.gross_notional = add_money(metrics.gross_notional, clamp_money(notional));
    net_notional += static_cast<WideInteger>(net) * market->second.last_price * multiple;
  }
  metrics.net_notional = clamp_money(net_notional >= 0 ? net_notional : -net_notional);

  if (state.account.cash <= 0) {
    metrics.margin_utilization_ppm = kPpmScale;
  } else {
    const WideInteger margin = state.account.margin_reserved > 0 ? state.account.margin_reserved : 0;
    const WideInteger ratio = margin * kPpmScale / state.account.cash;
    metrics.margin_utilization_ppm = static_cast<std::uint32_t>(
        std::min<WideInteger>(ratio, kPpmScale));
  }

  metrics_ = metrics;
  breaches_.clear();
  const auto breach = [this](std::string rule, WideInteger value, WideInteger limit) {
    breaches_.push_back(
        IntradayBreach{std::move(rule), clamp_money(value), clamp_money(limit)});
  };
  if (config_.max_daily_loss > 0 && metrics.daily_pnl < 0 &&
      static_cast<WideInteger>(metrics.daily_pnl) <= -static_cast<WideInteger>(config_.max_daily_loss)) {
    breach("max_daily_loss", -static_cast<WideInteger>(metrics.daily_pnl), config_.max_daily_loss);
  }
  if (config_.max_drawdown > 0 && metrics.drawdown >= config_.max_drawdown) {
    breach("max_drawdown", metrics.drawdown, config_.max_drawdown);
  }
  if (config_.max_gross_lots > 0 && metrics.gross_lots > config_.max_gross_lots) {
    breach("max_gross_lots", metrics.gross_lots, config_.max_gross_lots);
  }
  if (config_.max_gross_notional > 0 && metrics.gross_notional > config_.max_gross_notional) {
    breach("max_gross_notional", metrics.gross_notional, config_.max_gross_notional);
  }
  if (config_.max_net_notional > 0 && metrics.net_notional > config_.max_net_notional) {
    breach("max_net_notional", metrics.net_notional, config_.max_net_notional);
  }
  if (config_.max_margin_utilization_ppm > 0 &&
      metrics.margin_utilization_ppm > config_.max_margin_utilization_ppm) {
    breach("max_margin_utilization", metrics.margin_utilization_ppm,
           config_.max_margin_utilization_ppm);
  }

  if (!breaches_.empty() && !triggered_) {
    triggered_ = true;
    trigger(now_ns);
  }
  return metrics;
}

void IntradayRiskMonitor::trigger(TimeNs now_ns) {
  if (config_.flatten_on_breach) {
    flatten_positions(now_ns);
  }
  if (config_.block_on_breach) {
    block_new_orders(now_ns);
  }
}

void IntradayRiskMonitor::flatten_positions(TimeNs now_ns) {
  const OmsState& state = oms_.state();
  for (const auto& [instrument_id, position] : state.account.positions) {
    flatten_bucket(instrument_id, Side::Sell, Offset::CloseToday, position.long_today.quantity,
                   now_ns);
    flatten_bucket(instrument_id, Side::Sell, Offset::CloseYesterday,
                   position.long_yesterday.quantity, now_ns);
    flatten_bucket(instrument_id, Side::Buy, Offset::CloseToday, position.short_today.quantity,
                   now_ns);
    flatten_bucket(instrument_id, Side::Buy, Offset::CloseYesterday,
                   position.short_yesterday.quantity, now_ns);
  }
}

void IntradayRiskMonitor::flatten_bucket(std::string_view instrument_id, Side side, Offset offset,
                                         Quantity quantity, TimeNs now_ns) {
  if (quantity <= 0) {
    return;
  }
  const OmsState& state = oms_.state();
  const auto market = state.markets.find(instrument_id);
  if (market == state.markets.end()) {
    actions_.push_back("flatten-skipped:" + std::string(instrument_id) + ":missing-market");
    return;
  }
  Price price = side == Side::Sell ? market->second.bid_price : market->second.ask_price;
  if (price <= 0) {
    actions_.push_back("flatten-skipped:" + std::string(instrument_id) + ":missing-price");
    return;
  }
  Quantity lot = 1;
  const auto instrument = instruments_.find(instrument_id);
  if (instrument != instruments_.end() && instrument->second.lot_size > 0) {
    lot = instrument->second.lot_size;
  }
  quantity -= quantity % lot;
  if (quantity <= 0) {
    return;
  }
  const std::string identity = "risk-flatten:" + std::string(instrument_id) + ":" +
                               std::to_string(static_cast<int>(offset)) + ":" +
                               std::to_string(++flatten_sequence_);
  NewOrderCommand command;
  command.command_id = identity;
  command.order_id = identity;
  command.instrument_id = std::string(instrument_id);
  command.side = side;
  command.price = price;
  command.quantity = quantity;
  command.timestamp_ns = now_ns;
  command.owner_id = "risk";
  command.account_id = config_.account_id;
  command.strategy_id = "intraday-risk";
  command.offset = offset;
  command.time_in_force = TimeInForce::IOC;
  command.price_type = OrderPriceType::Limit;
  command.market_instrument_id = std::string(instrument_id);
  const Result result = oms_.submit(command);
  actions_.push_back(result.ok()
                         ? "flatten:" + std::string(instrument_id) + ":" + std::to_string(quantity)
                         : "flatten-failed:" + std::string(instrument_id) + ":" + result.detail);
}

void IntradayRiskMonitor::block_new_orders(TimeNs now_ns) {
  const std::string scope = config_.account_id.empty() ? "global" : "account";
  const Result result = oms_.set_kill_switch(scope, config_.account_id, true,
                                             "intraday risk limit breached", now_ns);
  actions_.push_back(result.ok() ? "kill-switch:" + scope : "kill-switch-failed");
}

void IntradayRiskMonitor::reset() {
  metrics_ = {};
  breaches_.clear();
  actions_.clear();
  initial_equity_ = 0;
  peak_equity_ = 0;
  initialized_ = false;
  triggered_ = false;
  flatten_sequence_ = 0;
}

}  // namespace oms
