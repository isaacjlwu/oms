#include "oms/live_pipeline.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace oms::live_pipeline {
namespace {

void reject(::live::RiskDecision& decision, RiskReasonCode code, std::string_view reason) {
  decision.approved = 0;
  decision.reason_code = static_cast<std::uint8_t>(code);
  copy_text(decision.reason, reason);
}

::live::OrderEvent base_event(const ::live::RiskDecision& decision) {
  ::live::OrderEvent event{};
  event.tick_id = decision.intent.tick_id;
  event.instrument_sequence = decision.intent.instrument_sequence;
  event.order_id = decision.intent.order_id;
  std::memcpy(event.instrument, decision.intent.instrument, sizeof(event.instrument));
  return event;
}

void apply_binding(::live::OrderEvent& event, const BrokerBinding& binding) {
  copy_text(event.order_ref, binding.order_ref);
  copy_text(event.order_sys_id, binding.order_sys_id);
}

}  // namespace

void LiveStrategy::on_event(const ::live::OrderEvent& event) {
  const std::string instrument = fixed_string(event.instrument);
  if (instrument.empty()) throw std::runtime_error("order event has an empty instrument");
  auto& state = states_[instrument];
  if (event.type == ::live::OrderEventType::PositionSnapshot) {
    state.position = event.position;
    state.has_snapshot = true;
    return;
  }
  const auto order = state.orders.find(event.order_id);
  if (order == state.orders.end()) return;

  if (event.type == ::live::OrderEventType::PartiallyFilled ||
      event.type == ::live::OrderEventType::Filled ||
      event.type == ::live::OrderEventType::Canceled) {
    if (event.cumulative_quantity > order->second.reported_cumulative) {
      const std::int64_t delta = event.cumulative_quantity - order->second.reported_cumulative;
      if (order->second.side == ::live::Side::Buy) {
        if (state.position > std::numeric_limits<std::int64_t>::max() - delta) {
          throw std::runtime_error("strategy position overflow");
        }
        state.position += delta;
      } else {
        if (state.position < std::numeric_limits<std::int64_t>::min() + delta) {
          throw std::runtime_error("strategy position overflow");
        }
        state.position -= delta;
      }
      order->second.reported_cumulative = event.cumulative_quantity;
    }
  }

  switch (event.type) {
    case ::live::OrderEventType::Filled:
    case ::live::OrderEventType::Canceled:
    case ::live::OrderEventType::Rejected:
    case ::live::OrderEventType::SendFailed:
      state.orders.erase(order);
      break;
    default: break;
  }
}

std::optional<::live::OrderIntent> LiveStrategy::on_tick(
    const ::live::NormalizedTick& tick, std::int64_t strategy_read_mono_ns,
    std::int64_t strategy_published_mono_ns) {
  const std::string instrument = fixed_string(tick.instrument);
  if (instrument.empty()) throw std::runtime_error("tick has an empty instrument");
  auto& state = states_[instrument];
  if (!state.has_snapshot ||
      (config_.max_orders != 0 && generated_orders_ >= config_.max_orders)) {
    return std::nullopt;
  }

  ::live::Side side = ::live::Side::Buy;
  std::int64_t quantity = config_.order_quantity;
  if (config_.mode == LiveStrategyMode::Target) {
    if (!state.orders.empty() || config_.target_position <= 0 ||
        state.position >= config_.target_position) {
      return std::nullopt;
    }
    quantity = std::min<std::int64_t>(quantity, config_.target_position - state.position);
  } else if (config_.mode == LiveStrategyMode::Aggressive) {
    if (config_.direction == LiveOrderDirection::Sell ||
        (config_.direction == LiveOrderDirection::Alternate && generated_orders_ % 2 != 0)) {
      side = ::live::Side::Sell;
    }
  } else {
    const double step = static_cast<double>(config_.grid_step_ticks) *
                        static_cast<double>(config_.price_tick);
    if (state.grid_anchor == 0.0) {
      state.grid_anchor = config_.grid_anchor_price > 0.0 ? config_.grid_anchor_price : tick.last_price;
      return std::nullopt;
    }
    if (tick.last_price <= state.grid_anchor - step) {
      side = ::live::Side::Buy;
      state.grid_anchor -= step;
    } else if (tick.last_price >= state.grid_anchor + step) {
      side = ::live::Side::Sell;
      state.grid_anchor += step;
    } else {
      return std::nullopt;
    }
  }
  if (quantity <= 0 || quantity > std::numeric_limits<std::int32_t>::max()) {
    throw std::runtime_error("invalid strategy order quantity");
  }

  const double fallback = side == ::live::Side::Buy ? tick.upper_limit : tick.lower_limit;
  double price = side == ::live::Side::Buy ? tick.ask_price : tick.bid_price;
  if (!std::isfinite(price) || price <= 0.0 || price < tick.lower_limit ||
      price > tick.upper_limit) {
    price = fallback;
  }
  const double direction = side == ::live::Side::Buy ? 1.0 : -1.0;
  price += direction * static_cast<double>(config_.price_offset_ticks) *
           static_cast<double>(config_.price_tick);
  if (std::isfinite(tick.lower_limit) && std::isfinite(tick.upper_limit) &&
      tick.lower_limit >= 0.0 && tick.lower_limit <= tick.upper_limit) {
    price = std::clamp(price, tick.lower_limit, tick.upper_limit);
  }

  ::live::OrderIntent intent{};
  intent.tick_id = tick.tick_id;
  intent.instrument_sequence = tick.instrument_sequence;
  intent.order_id = next_order_id_;
  intent.market_published_mono_ns = tick.published_mono_ns;
  intent.strategy_read_mono_ns = strategy_read_mono_ns;
  intent.strategy_published_mono_ns = strategy_published_mono_ns;
  std::memcpy(intent.instrument, tick.instrument, sizeof(intent.instrument));
  std::memcpy(intent.exchange, tick.exchange, sizeof(intent.exchange));
  intent.price = price;
  intent.upper_limit = tick.upper_limit;
  intent.lower_limit = tick.lower_limit;
  intent.quantity = static_cast<std::int32_t>(quantity);
  intent.side = side;
  intent.offset = ::live::Offset::Open;
  intent.time_in_force = ::live::TimeInForce::IOC;
  return intent;
}

void LiveStrategy::commit(const ::live::OrderIntent& intent) {
  auto& state = states_[fixed_string(intent.instrument)];
  const auto [order, inserted] =
      state.orders.emplace(intent.order_id, OrderState{intent.side, 0});
  if (!inserted) throw std::runtime_error("duplicate strategy order_id");
  ++generated_orders_;
  if (next_order_id_ == std::numeric_limits<std::uint64_t>::max()) {
    throw std::runtime_error("strategy order_id exhausted");
  }
  ++next_order_id_;
}

::live::RiskDecision evaluate_risk(const ::live::OrderIntent& intent,
                                   std::int64_t risk_read_mono_ns,
                                   std::int64_t risk_published_mono_ns,
                                   const RiskLimits& limits) {
  ::live::RiskDecision decision{};
  decision.intent = intent;
  decision.risk_read_mono_ns = risk_read_mono_ns;
  decision.risk_published_mono_ns = risk_published_mono_ns;

  if (intent.quantity <= 0) {
    reject(decision, RiskReasonCode::InvalidQuantity, "order quantity must be positive");
    return decision;
  }
  if (limits.max_order_quantity <= 0 || intent.quantity > limits.max_order_quantity) {
    reject(decision, RiskReasonCode::QuantityLimit,
           "order quantity exceeds risk.max_order_quantity");
    return decision;
  }
  if (!std::isfinite(intent.price) || intent.price <= 0.0) {
    reject(decision, RiskReasonCode::InvalidPrice, "order price must be finite and positive");
    return decision;
  }
  const long double notional = static_cast<long double>(intent.price) * intent.quantity;
  if (!std::isfinite(limits.max_order_notional) || limits.max_order_notional < 0.0 ||
      notional > static_cast<long double>(limits.max_order_notional)) {
    reject(decision, RiskReasonCode::NotionalLimit,
           "order notional exceeds risk.max_order_notional");
    return decision;
  }
  if (!std::isfinite(intent.lower_limit) || !std::isfinite(intent.upper_limit) ||
      intent.lower_limit < 0.0 || intent.upper_limit <= 0.0 ||
      intent.lower_limit > intent.upper_limit || intent.price < intent.lower_limit ||
      intent.price > intent.upper_limit) {
    reject(decision, RiskReasonCode::PriceBand, "order price is outside the price limits");
    return decision;
  }
  if (limits.max_market_age_ns < 0 || intent.market_published_mono_ns <= 0 ||
      risk_read_mono_ns < intent.market_published_mono_ns ||
      risk_read_mono_ns - intent.market_published_mono_ns > limits.max_market_age_ns) {
    reject(decision, RiskReasonCode::StaleMarket, "market data timestamp is invalid or stale");
    return decision;
  }

  decision.approved = 1;
  decision.reason_code = static_cast<std::uint8_t>(RiskReasonCode::None);
  copy_text(decision.reason, "approved");
  return decision;
}

bool price_from_double(double price, Price tick, Price& converted) noexcept {
  constexpr long double kMaxExactInteger = static_cast<long double>(Price{1} << 53);
  if (!std::isfinite(price) || price <= 0.0 || tick <= 0) return false;
  const long double input = static_cast<long double>(price);
  const long double nearest = std::round(input);
  if (std::abs(input - nearest) > 0.000001L || nearest <= 0.0 || nearest > kMaxExactInteger) {
    return false;
  }
  const Price integer = static_cast<Price>(nearest);
  if (integer % tick != 0) return false;
  const double roundtrip = static_cast<double>(integer);
  if (roundtrip != price && std::abs(static_cast<long double>(roundtrip) - input) > 0.000001L) {
    return false;
  }
  converted = integer;
  return true;
}

std::optional<NewOrderIntent> make_new_order_intent(const ::live::RiskDecision& decision,
                                                    Price price_tick,
                                                    std::string_view expected_instrument,
                                                    std::string_view expected_exchange,
                                                    std::string_view account_id,
                                                    std::string& error) {
  const ::live::OrderIntent& source = decision.intent;
  const std::string instrument = fixed_string(source.instrument);
  const std::string exchange = fixed_string(source.exchange);
  Price price = 0;
  if (decision.approved != 1) {
    error = "risk decision is not approved";
    return std::nullopt;
  }
  if (source.order_id == 0) {
    error = "order_id must be positive";
    return std::nullopt;
  }
  if (instrument.empty() || instrument != expected_instrument || exchange != expected_exchange) {
    error = "instrument or exchange does not match trader configuration";
    return std::nullopt;
  }
  if (source.quantity <= 0 || !price_from_double(source.price, price_tick, price)) {
    error = "price or quantity cannot be represented on the configured price tick";
    return std::nullopt;
  }

  NewOrderIntent result;
  result.order_id = std::to_string(source.order_id);
  result.command_id = "live-command:" + result.order_id;
  result.instrument_id = instrument;
  result.quantity = source.quantity;
  result.price = price;
  result.owner_id = "live_strategy";
  result.account_id = account_id;
  result.strategy_id = "live_strategy";
  result.market_instrument_id = instrument;
  result.price_type = OrderPriceType::Limit;
  switch (source.side) {
    case ::live::Side::Buy: result.side = Side::Buy; break;
    case ::live::Side::Sell: result.side = Side::Sell; break;
    default: error = "unsupported order side"; return std::nullopt;
  }
  switch (source.offset) {
    case ::live::Offset::Open: result.offset = Offset::Open; break;
    case ::live::Offset::CloseToday: result.offset = Offset::CloseToday; break;
    case ::live::Offset::CloseYesterday: result.offset = Offset::CloseYesterday; break;
    default: error = "unsupported order offset"; return std::nullopt;
  }
  switch (source.time_in_force) {
    case ::live::TimeInForce::GFD: result.time_in_force = TimeInForce::GFD; break;
    case ::live::TimeInForce::IOC: result.time_in_force = TimeInForce::IOC; break;
    default: error = "unsupported time in force"; return std::nullopt;
  }
  return result;
}

::live::OrderEvent make_submission_event(const ::live::RiskDecision& decision,
                                         const BrokerBinding& binding,
                                         ::live::OrderEventType type,
                                         std::int64_t send_enter_mono_ns,
                                         std::int64_t send_return_mono_ns,
                                         std::string_view text) {
  ::live::OrderEvent event = base_event(decision);
  event.type = type;
  event.send_enter_mono_ns = send_enter_mono_ns;
  event.send_return_mono_ns = send_return_mono_ns;
  event.leaves_quantity = decision.intent.quantity;
  apply_binding(event, binding);
  copy_text(event.text, text);
  return event;
}

::live::OrderEvent make_risk_rejection_event(const ::live::RiskDecision& decision,
                                             std::int64_t callback_mono_ns) {
  ::live::OrderEvent event = base_event(decision);
  event.type = ::live::OrderEventType::Rejected;
  event.callback_mono_ns = callback_mono_ns;
  event.leaves_quantity = decision.intent.quantity;
  copy_text(event.text, fixed_string(decision.reason));
  return event;
}

std::optional<::live::OrderEvent> make_execution_event(const ExecutionReport& report,
                                                       const ::live::RiskDecision& decision,
                                                       const BrokerBinding& binding,
                                                       std::int64_t callback_mono_ns,
                                                       std::int64_t send_enter_mono_ns,
                                                       std::int64_t send_return_mono_ns) {
  ::live::OrderEvent event = base_event(decision);
  switch (report.type) {
    case ReportType::Accepted:
      event.type = report.cumulative_quantity > 0 ? ::live::OrderEventType::PartiallyFilled
                                                  : ::live::OrderEventType::Accepted;
      break;
    case ReportType::Rejected: event.type = ::live::OrderEventType::Rejected; break;
    case ReportType::Trade:
      event.type = report.leaves_quantity == 0 ? ::live::OrderEventType::Filled
                                               : ::live::OrderEventType::PartiallyFilled;
      break;
    case ReportType::Canceled: event.type = ::live::OrderEventType::Canceled; break;
    default: return std::nullopt;
  }
  event.send_enter_mono_ns = send_enter_mono_ns;
  event.send_return_mono_ns = send_return_mono_ns;
  event.callback_mono_ns = callback_mono_ns;
  event.cumulative_quantity = report.cumulative_quantity;
  event.leaves_quantity = report.leaves_quantity;
  event.last_quantity = report.last_quantity;
  event.last_price = static_cast<double>(report.last_price);
  apply_binding(event, binding);
  copy_text(event.text, report.text);
  return event;
}

}  // namespace oms::live_pipeline
