#include "oms/oms.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

template <typename T>
const std::string& command_id(const T& command) {
  return command.command_id;
}

const std::string& command_id(const Command& command) {
  return std::visit([](const auto& value) -> const std::string& { return value.command_id; }, command);
}

bool same_report(const ExecutionReport& left, const ExecutionReport& right) {
  ExecutionReport lhs = left;
  ExecutionReport rhs = right;
  lhs.poss_dup = false;
  rhs.poss_dup = false;
  return lhs == rhs;
}

Result failure(ErrorCode code, std::string detail, RiskReason risk = RiskReason::None) {
  return Result{code, risk, false, std::move(detail)};
}

bool fits(WideInteger value) {
  return value >= std::numeric_limits<std::int64_t>::min() &&
         value <= std::numeric_limits<std::int64_t>::max();
}

bool addition_fits(std::int64_t left, std::int64_t right) {
  return fits(static_cast<WideInteger>(left) + right);
}

NewOrderIntent make_intent(const NewOrderCommand& command, const BrokerBinding& binding = {}) {
  return NewOrderIntent{command.command_id,         command.order_id,   command.instrument_id,
                        command.side,               command.price,      command.quantity,
                        command.owner_id,           command.account_id, command.strategy_id,
                        command.offset,             command.time_in_force,
                        command.price_type,         command.market_instrument_id,
                        binding};
}

struct TradeValues {
  Money notional{0};
  Money margin{0};
  Money fee{0};
  Money cash_delta{0};
  Money reserved_cash{0};
  Money reserved_margin{0};
  Money reserved_fee{0};
  Money reserved_turnover{0};
};

std::optional<TradeValues> trade_values(const Instrument& instrument, const Order& order,
                                        const ExecutionReport& report) {
  if (report.last_quantity <= 0 || report.last_price <= 0 ||
      report.last_quantity % instrument.lot_size != 0) {
    return std::nullopt;
  }
  const WideInteger notional = static_cast<WideInteger>(report.last_price) * report.last_quantity *
                               instrument.volume_multiple;
  const WideInteger reserved_turnover = static_cast<WideInteger>(order.command.price) *
                                        report.last_quantity * instrument.volume_multiple;
  const WideInteger lots = report.last_quantity / instrument.lot_size;
  WideInteger margin = 0;
  WideInteger reserved_margin = 0;
  WideInteger fee = 0;
  WideInteger reserved_fee = 0;
  if (order.command.offset == Offset::Open) {
    const std::int64_t rate = order.command.side == Side::Buy ? instrument.long_margin_rate
                                                              : instrument.short_margin_rate;
    margin = rate == 0 ? notional
                       : (notional * rate + instrument.margin_rate_scale - 1) /
                             instrument.margin_rate_scale;
    const WideInteger reserved_notional = reserved_turnover;
    reserved_margin = rate == 0 ? reserved_notional
                                : (reserved_notional * rate + instrument.margin_rate_scale - 1) /
                                      instrument.margin_rate_scale;
    fee = lots * instrument.open_fee +
          (notional * instrument.open_fee_rate + instrument.fee_rate_scale - 1) /
              instrument.fee_rate_scale;
    reserved_fee = lots * instrument.open_fee +
                   (reserved_turnover * instrument.open_fee_rate + instrument.fee_rate_scale - 1) /
                       instrument.fee_rate_scale;
  } else {
    const Money fee_per_lot = order.command.offset == Offset::CloseToday ? instrument.close_today_fee
                                                                         : instrument.close_yesterday_fee;
    const std::int64_t fee_rate = order.command.offset == Offset::CloseToday
                                      ? instrument.close_today_fee_rate
                                      : instrument.close_yesterday_fee_rate;
    fee = lots * fee_per_lot +
          (notional * fee_rate + instrument.fee_rate_scale - 1) / instrument.fee_rate_scale;
    reserved_fee = lots * fee_per_lot +
                   (reserved_turnover * fee_rate + instrument.fee_rate_scale - 1) /
                       instrument.fee_rate_scale;
  }
  const bool final_fill = report.cumulative_quantity == order.command.quantity;
  const bool reservation_released = order.status == OrderStatus::Canceled;
  TradeValues values;
  values.notional = static_cast<Money>(notional);
  values.margin = static_cast<Money>(margin);
  values.fee = static_cast<Money>(fee);
  values.reserved_cash = reservation_released ? 0 : final_fill ? order.buy_reserved : static_cast<Money>(reserved_margin + reserved_fee);
  values.reserved_margin = reservation_released ? 0 : final_fill ? order.margin_reserved : static_cast<Money>(reserved_margin);
  values.reserved_fee = reservation_released ? 0 : final_fill ? order.fee_reserved : static_cast<Money>(reserved_fee);
  values.reserved_turnover = reservation_released ? 0 : final_fill ? order.turnover_reserved : static_cast<Money>(reserved_turnover);
  if (!fits(notional) || !fits(margin) || !fits(fee) || !fits(reserved_margin) ||
      !fits(reserved_fee) || !fits(reserved_turnover) ||
      values.reserved_cash > order.buy_reserved || values.reserved_margin > order.margin_reserved ||
      values.reserved_fee > order.fee_reserved || values.reserved_turnover > order.turnover_reserved) {
    return std::nullopt;
  }
  if (order.command.offset == Offset::Open) {
    values.cash_delta = -values.margin - values.fee;
  } else if (instrument.long_margin_rate == 0 && instrument.short_margin_rate == 0) {
    values.cash_delta = order.command.side == Side::Sell ? values.notional - values.fee
                                                         : -values.notional - values.fee;
  } else {
    const std::int64_t position_rate = order.command.side == Side::Sell ? instrument.long_margin_rate
                                                                        : instrument.short_margin_rate;
    const WideInteger released = (notional * position_rate + instrument.margin_rate_scale - 1) /
                                 instrument.margin_rate_scale;
    if (!fits(released)) {
      return std::nullopt;
    }
    values.cash_delta = static_cast<Money>(released) - values.fee;
  }
  return values;
}

void update_usage(TurnoverUsage& usage, Money actual_delta, Money reserved_delta) {
  usage.actual += actual_delta;
  usage.reserved += reserved_delta;
}

}  // namespace

Oms::Oms(RiskEngine risk, TradeGateway& gateway, Account initial_account,
         std::unique_ptr<Journal> journal)
    : risk_(std::move(risk)),
      gateway_(gateway),
      journal_(std::move(journal)),
      report_queue_(65536),
      market_queue_(65536) {
  state_.account = std::move(initial_account);
  rebuild_derived();
  gateway_.set_report_handler([this](const ExecutionReport& report) {
    (void)enqueue_report(report);
  });
}

Result Oms::duplicate_command(const CommandRecord& record) const {
  Result result = record.result;
  result.duplicate = true;
  return result;
}

Result Oms::submit(const NewOrderCommand& command) { return submit_command(Command(command)); }
Result Oms::submit(const CancelOrderCommand& command) { return submit_command(Command(command)); }

Result Oms::submit_command(const Command& command) {
  const std::string& id = std::visit([](const auto& value) -> const std::string& {
    return command_id(value);
  }, command);
  if (const auto existing = state_.commands.find(id); existing != state_.commands.end()) {
    if (existing->second.command != command) {
      return failure(ErrorCode::CommandConflict, "command id already has different content");
    }
    return duplicate_command(existing->second);
  }
  try {
    return std::visit([this](const auto& value) {
      if constexpr (std::is_same_v<std::decay_t<decltype(value)>, NewOrderCommand>) {
        return submit_new(value);
      } else {
        return submit_cancel(value);
      }
    }, command);
  } catch (const std::exception& error) {
    lock("global", "", "command application failure: " + std::string(error.what()), 0);
    return failure(ErrorCode::JournalError, error.what());
  }
}

Result Oms::submit_new(const NewOrderCommand& command) {
  if (state_.orders.contains(command.order_id)) {
    const Result result = failure(ErrorCode::CommandConflict, "order id already exists");
    const CommandRecord record{command, result};
    append_journal(record);
    state_.commands.emplace(command.command_id, record);
    return result;
  }

  const RiskPlan plan = risk_.check_new(command, state_);
  if (!plan.ok()) {
    const CommandRecord record{command, plan.result};
    append_journal(record);
    state_.commands.emplace(command.command_id, record);
    return plan.result;
  }

  append_journal(plan);
  apply_risk_plan(plan);
  if (recovering_) {
    return {};
  }
  const NewOrderIntent intent = intent_for(state_.orders.at(command.order_id));
  const bool accepted = gateway_.send_new(intent);
  append_journal(GatewayResult{command.command_id, command.order_id, accepted,
                               accepted ? "submitted" : "gateway rejected new-order submission"});
  if (!accepted) {
    Order& stored = state_.orders.at(command.order_id);
    release_reservation(stored);
    stored.status = OrderStatus::Rejected;
    const Result result = failure(ErrorCode::GatewayUnavailable, "gateway rejected new-order submission");
    state_.commands.at(command.command_id).result = result;
    record_outcome(stored, command.timestamp_ns, false, false, true);
    return result;
  }
  return {};
}

Result Oms::submit_cancel(const CancelOrderCommand& command) {
  auto record_result = [&](Result result) {
    const CommandRecord record{command, result};
    append_journal(record);
    state_.commands.emplace(command.command_id, record);
    return result;
  };
  if (command.command_id.empty() || command.order_id.empty()) {
    return record_result(failure(ErrorCode::RiskRejected, "InvalidField", RiskReason::InvalidField));
  }
  const auto order_it = state_.orders.find(command.order_id);
  if (order_it == state_.orders.end()) {
    return record_result(failure(ErrorCode::UnknownOrder, "cancel references an unknown order"));
  }
  Order& order = order_it->second;
  if (terminal(order.status) || order.status == OrderStatus::PendingCancel) {
    return record_result(failure(ErrorCode::InvalidState, "order cannot transition to PendingCancel"));
  }

  const OrderStatus previous = order.status;
  const CommandRecord record{command, Result{}};
  append_journal(record);
  state_.commands.emplace(command.command_id, record);
  order.status = OrderStatus::PendingCancel;
  record_outcome(order, command.timestamp_ns, false, true, false);
  if (!recovering_) {
    const bool accepted = gateway_.send_cancel(CancelOrderIntent{command.command_id, command.order_id,
                                                                 order.binding});
    append_journal(GatewayResult{command.command_id, command.order_id, accepted,
                                 accepted ? "submitted" : "gateway rejected cancel submission"});
    if (!accepted) {
      order.status = previous;
      const Result result = failure(ErrorCode::GatewayUnavailable, "gateway rejected cancel submission");
      state_.commands.at(command.command_id).result = result;
      return result;
    }
  }
  return {};
}

void Oms::append_journal(const JournalPayload& payload) {
  if (recovering_ || !journal_) {
    return;
  }
  const std::uint64_t sequence = state_.journal_sequence + 1;
  if (sequence == 0) {
    throw std::overflow_error("journal sequence overflow");
  }
  journal_->append(JournalRecord{sequence, payload});
  state_.journal_sequence = sequence;
}

void Oms::apply_risk_plan(const RiskPlan& plan) {
  if (!plan.ok()) {
    state_.commands.emplace(plan.command.command_id, CommandRecord{plan.command, plan.result});
    return;
  }
  Order order;
  order.command = plan.command;
  order.buy_reserved = plan.margin_reserve + plan.fee_reserve;
  order.margin_reserved = plan.margin_reserve;
  order.fee_reserved = plan.fee_reserve;
  order.turnover_reserved = plan.notional;
  if (plan.command.offset != Offset::Open) {
    order.close_reserved = plan.command.quantity;
    Position& position = state_.account.positions[plan.command.instrument_id];
    position.bucket(plan.command.side, plan.command.offset).close_reserved += plan.command.quantity;
  }
  state_.account.buy_reserved += order.buy_reserved;
  state_.account.margin_reserved += order.margin_reserved;
  state_.account.fee_reserved += order.fee_reserved;
  change_turnover(plan.command, 0, plan.notional);
  state_.rate_timestamps.push_back(plan.command.timestamp_ns);
  state_.orders.emplace(plan.command.order_id, std::move(order));
  state_.commands.emplace(plan.command.command_id, CommandRecord{plan.command, plan.result});
  add_active(state_.orders.at(plan.command.order_id));
  record_outcome(state_.orders.at(plan.command.order_id), plan.command.timestamp_ns, true, false, false);
}

Result Oms::apply(const ExecutionReport& report) {
  try {
    return apply_report(report);
  } catch (const std::exception& error) {
    lock("global", "", "report application failure: " + std::string(error.what()), report.timestamp_ns);
    return failure(ErrorCode::JournalError, error.what());
  }
}

Result Oms::apply_report(const ExecutionReport& report) {
  if (report.report_id.empty() ||
      static_cast<std::uint8_t>(report.type) < static_cast<std::uint8_t>(ReportType::Accepted) ||
      static_cast<std::uint8_t>(report.type) > static_cast<std::uint8_t>(ReportType::ReconcileRequired)) {
    return failure(ErrorCode::InvalidReport, "report id and type are required");
  }
  if (report.type == ReportType::Trade && !report.trade_id.empty()) {
    const auto existing = trade_index_.find(report.trade_id);
    if (existing != trade_index_.end()) {
      const Trade& trade = state_.trades[existing->second];
      if (trade.order_id != report.order_id || trade.quantity != report.last_quantity ||
          trade.price != report.last_price) {
        return failure(ErrorCode::ReportConflict, "trade id already has different content");
      }
      Result result;
      result.duplicate = true;
      return result;
    }
  }
  if (retain_reports_) {
    if (const auto existing = state_.reports.find(report.report_id); existing != state_.reports.end()) {
      if (!same_report(existing->second, report)) {
        return failure(ErrorCode::ReportConflict, "report id already has different content");
      }
      Result result;
      result.duplicate = true;
      return result;
    }
  } else if (!report_id_hashes_.insert(std::hash<std::string_view>{}(report.report_id)).second) {
    Result result;
    result.duplicate = true;
    return result;
  }

  Order* order = nullptr;
  if (report.type != ReportType::SessionConnected && report.type != ReportType::SessionDisconnected) {
    const auto order_it = state_.orders.find(report.order_id);
    if (order_it == state_.orders.end()) {
      return failure(ErrorCode::UnknownOrder, "report references an unknown order");
    }
    order = &order_it->second;
  }

  std::optional<TradeValues> values;
  const Instrument* instrument = nullptr;
  if (order != nullptr) {
    const OrderStatus status = order->status;
    switch (report.type) {
      case ReportType::Accepted:
        if (terminal(status)) {
          return failure(ErrorCode::InvalidState, "accepted report cannot modify a terminal order");
        }
        break;
      case ReportType::Rejected:
        if (status != OrderStatus::PendingNew || order->cumulative_quantity != 0) {
          return failure(ErrorCode::InvalidState, "reject is only valid for an unfilled PendingNew order");
        }
        break;
      case ReportType::Trade: {
        if (status != OrderStatus::PendingNew && status != OrderStatus::Accepted &&
            status != OrderStatus::PartiallyFilled && status != OrderStatus::PendingCancel &&
            status != OrderStatus::Canceled) {
          return failure(ErrorCode::InvalidState, "trade is invalid in the current order state");
        }
        const WideInteger expected_cumulative = static_cast<WideInteger>(order->cumulative_quantity) +
                                                report.last_quantity;
        if (expected_cumulative != report.cumulative_quantity ||
            report.cumulative_quantity > order->command.quantity ||
            report.leaves_quantity != order->command.quantity - report.cumulative_quantity) {
          return failure(ErrorCode::InvalidReport, "inconsistent cumulative, last, or leaves quantity");
        }
        if ((order->command.side == Side::Buy && report.last_price > order->command.price) ||
            (order->command.side == Side::Sell && report.last_price < order->command.price)) {
          return failure(ErrorCode::InvalidReport, "trade price violates the limit price");
        }
        instrument = risk_.find_instrument(order->command.instrument_id);
        if (instrument == nullptr) {
          return failure(ErrorCode::InvalidReport, "trade instrument is not configured");
        }
        values = trade_values(*instrument, *order, report);
        if (!values || !addition_fits(order->turnover, values->notional) ||
            !addition_fits(state_.account.cash, values->cash_delta)) {
          return failure(ErrorCode::InvalidReport, "trade arithmetic overflow");
        }
        if (order->command.offset != Offset::Open) {
          const auto position_it = state_.account.positions.find(order->command.instrument_id);
          if (position_it == state_.account.positions.end()) {
            return failure(ErrorCode::InvalidReport, "close trade has no position bucket");
          }
          const PositionBucket& bucket = position_it->second.bucket(order->command.side,
                                                                    order->command.offset);
          if (bucket.quantity < report.last_quantity ||
              (status != OrderStatus::Canceled &&
               (bucket.close_reserved < report.last_quantity ||
                order->close_reserved < report.last_quantity))) {
            return failure(ErrorCode::InvalidReport, "close trade exceeds its reserved bucket");
          }
        }
        break;
      }
      case ReportType::CancelAccepted:
        if (terminal(status)) {
          return failure(ErrorCode::InvalidState, "cancel acknowledgement is invalid in a terminal state");
        }
        break;
      case ReportType::Canceled:
        if (terminal(status)) {
          return failure(ErrorCode::InvalidState, "cancel is invalid in a terminal state");
        }
        break;
      case ReportType::CancelRejected:
        if (status != OrderStatus::PendingCancel) {
          return failure(ErrorCode::InvalidState, "cancel reject requires PendingCancel");
        }
        break;
      case ReportType::ReconcileRequired:
      case ReportType::SessionConnected:
      case ReportType::SessionDisconnected:
        break;
    }
  }

  append_journal(report);
  if (retain_reports_) {
    state_.reports.emplace(report.report_id, report);
  }
  if (report.type == ReportType::SessionConnected) {
    state_.session_connected = true;
    return {};
  }
  if (report.type == ReportType::SessionDisconnected) {
    state_.session_connected = false;
    return {};
  }
  if (report.type == ReportType::ReconcileRequired) {
    state_.reconcile_required.insert(report.order_id);
    lock("global", "", "reconciliation required for " + report.order_id, report.timestamp_ns);
    return {};
  }

  Order& stored = *order;
  switch (report.type) {
    case ReportType::Accepted:
      if (stored.status == OrderStatus::PendingNew) {
        stored.status = OrderStatus::Accepted;
      }
      break;
    case ReportType::Rejected:
      release_reservation(stored);
      stored.status = OrderStatus::Rejected;
      record_outcome(stored, report.timestamp_ns, false, false, true);
      break;
    case ReportType::Trade: {
      const bool after_cancel = stored.status == OrderStatus::Canceled;
      PositionAggregate& aggregate = state_.exposure.at(scope_key(stored.command.account_id,
                                                                  stored.command.instrument_id));
      if (!after_cancel) {
        if (stored.command.offset == Offset::Open) {
          if (stored.command.side == Side::Buy) {
            aggregate.pending_open_long -= report.last_quantity;
          } else {
            aggregate.pending_open_short -= report.last_quantity;
          }
        } else if (stored.command.side == Side::Sell) {
          aggregate.pending_close_long -= report.last_quantity;
        } else {
          aggregate.pending_close_short -= report.last_quantity;
        }
      }
      Position& position = state_.account.positions[stored.command.instrument_id];
      if (stored.command.offset == Offset::Open) {
        PositionBucket& bucket = stored.command.side == Side::Buy ? position.long_today
                                                                  : position.short_today;
        bucket.quantity += report.last_quantity;
      } else {
        PositionBucket& bucket = position.bucket(stored.command.side, stored.command.offset);
        bucket.quantity -= report.last_quantity;
        if (!after_cancel) {
          bucket.close_reserved -= report.last_quantity;
          stored.close_reserved -= report.last_quantity;
        }
      }
      stored.buy_reserved -= values->reserved_cash;
      stored.margin_reserved -= values->reserved_margin;
      stored.fee_reserved -= values->reserved_fee;
      stored.turnover_reserved -= values->reserved_turnover;
      state_.account.buy_reserved -= values->reserved_cash;
      state_.account.margin_reserved -= values->reserved_margin;
      state_.account.fee_reserved -= values->reserved_fee;
      state_.account.cash += values->cash_delta;
      change_turnover(stored.command, values->notional, -values->reserved_turnover);
      stored.turnover += values->notional;
      stored.cumulative_quantity = report.cumulative_quantity;
      state_.trades.push_back(Trade{report.report_id, report.order_id, stored.command.instrument_id,
                                    stored.command.side, report.last_price, report.last_quantity,
                                    report.timestamp_ns,
                                    report.trade_id.empty() ? report.report_id : report.trade_id,
                                    stored.command.offset, stored.command.owner_id,
                                    stored.command.account_id, stored.command.strategy_id});
      trade_index_.emplace(state_.trades.back().trade_id, state_.trades.size() - 1);
      if (stored.cumulative_quantity == stored.command.quantity) {
        if (!after_cancel) {
          release_reservation(stored);
        }
        stored.status = OrderStatus::Filled;
      } else if (after_cancel) {
        stored.status = OrderStatus::Canceled;
      } else if (stored.status != OrderStatus::PendingCancel) {
        stored.status = OrderStatus::PartiallyFilled;
      }
      break;
    }
    case ReportType::CancelAccepted:
      stored.status = OrderStatus::PendingCancel;
      break;
    case ReportType::Canceled:
      release_reservation(stored);
      stored.status = OrderStatus::Canceled;
      break;
    case ReportType::CancelRejected:
      stored.status = stored.cumulative_quantity > 0 ? OrderStatus::PartiallyFilled : OrderStatus::Accepted;
      break;
    case ReportType::SessionConnected:
    case ReportType::SessionDisconnected:
    case ReportType::ReconcileRequired:
      break;
  }
  return {};
}

void Oms::release_reservation(Order& order) {
  state_.account.buy_reserved -= order.buy_reserved;
  state_.account.margin_reserved -= order.margin_reserved;
  state_.account.fee_reserved -= order.fee_reserved;
  order.buy_reserved = 0;
  order.margin_reserved = 0;
  order.fee_reserved = 0;
  if (order.close_reserved != 0) {
    Position& position = state_.account.positions.at(order.command.instrument_id);
    position.bucket(order.command.side, order.command.offset).close_reserved -= order.close_reserved;
    order.close_reserved = 0;
  }
  if (order.turnover_reserved != 0) {
    change_turnover(order.command, 0, -order.turnover_reserved);
    order.turnover_reserved = 0;
  }
  remove_active(order);
}

void Oms::add_active(Order& order) {
  const std::string key = scope_key(order.command.account_id, order.command.instrument_id);
  if (state_.active_orders[key].insert(order.command.order_id).second) {
    ActivePriceIndex& prices = state_.active_prices[key];
    if (order.command.price_type == OrderPriceType::Counterparty) {
      ++(order.command.side == Side::Buy ? prices.buy_counterparty : prices.sell_counterparty);
    } else {
      ++(order.command.side == Side::Buy ? prices.buy_limits : prices.sell_limits)[order.command.price];
    }
  }
  change_exposure(order, 1);
}

void Oms::remove_active(Order& order) {
  const std::string key = scope_key(order.command.account_id, order.command.instrument_id);
  const auto active = state_.active_orders.find(key);
  if (active != state_.active_orders.end()) {
    if (active->second.erase(order.command.order_id) != 0) {
      const auto price_it = state_.active_prices.find(key);
      if (price_it != state_.active_prices.end()) {
        ActivePriceIndex& prices = price_it->second;
        if (order.command.price_type == OrderPriceType::Counterparty) {
          --(order.command.side == Side::Buy ? prices.buy_counterparty : prices.sell_counterparty);
        } else {
          auto& limits = order.command.side == Side::Buy ? prices.buy_limits : prices.sell_limits;
          const auto price = limits.find(order.command.price);
          if (price != limits.end() && --price->second == 0) {
            limits.erase(price);
          }
        }
        if (prices.buy_limits.empty() && prices.sell_limits.empty() &&
            prices.buy_counterparty == 0 && prices.sell_counterparty == 0) {
          state_.active_prices.erase(price_it);
        }
      }
    }
    if (active->second.empty()) {
      state_.active_orders.erase(active);
    }
  }
  change_exposure(order, -1);
}

void Oms::change_exposure(const Order& order, int direction) {
  const std::string key = scope_key(order.command.account_id, order.command.instrument_id);
  PositionAggregate& aggregate = state_.exposure[key];
  if (order.command.side == Side::Buy) {
    aggregate.active_buy += direction;
  } else {
    aggregate.active_sell += direction;
  }
  const Quantity quantity = (order.command.quantity - order.cumulative_quantity) * direction;
  if (order.command.offset == Offset::Open) {
    if (order.command.side == Side::Buy) {
      aggregate.pending_open_long += quantity;
    } else {
      aggregate.pending_open_short += quantity;
    }
  } else if (order.command.side == Side::Sell) {
    aggregate.pending_close_long += quantity;
  } else {
    aggregate.pending_close_short += quantity;
  }
}

void Oms::change_turnover(const NewOrderCommand& command, Money actual_delta, Money reserved_delta) {
  update_usage(state_.daily_turnover, actual_delta, reserved_delta);
  if (!command.owner_id.empty()) {
    update_usage(state_.owner_turnover[command.owner_id], actual_delta, reserved_delta);
  }
  if (!command.account_id.empty()) {
    update_usage(state_.account_turnover[command.account_id], actual_delta, reserved_delta);
  }
  if (!command.strategy_id.empty()) {
    update_usage(state_.strategy_turnover[command.strategy_id], actual_delta, reserved_delta);
  }
  update_usage(state_.instrument_turnover[command.instrument_id], actual_delta, reserved_delta);
}

void Oms::record_outcome(const Order& order, TimeNs timestamp_ns, bool new_order, bool cancel,
                         bool rejected_order) {
  state_.outcomes.push_back(RiskOutcome{timestamp_ns, order.command.account_id,
                                        order.command.strategy_id, new_order, cancel, rejected_order});
  const TimeNs window = risk_.config().outcome_window_ns;
  if (window <= 0) {
    return;
  }
  std::size_t orders = 0;
  std::size_t cancels = 0;
  std::size_t rejects = 0;
  for (auto it = state_.outcomes.rbegin(); it != state_.outcomes.rend(); ++it) {
    const WideInteger elapsed = static_cast<WideInteger>(timestamp_ns) - it->timestamp_ns;
    if (elapsed >= window) {
      break;
    }
    if (elapsed < 0 || it->account_id != order.command.account_id ||
        it->strategy_id != order.command.strategy_id) {
      continue;
    }
    orders += it->new_order ? 1U : 0U;
    cancels += it->cancel ? 1U : 0U;
    rejects += it->rejected ? 1U : 0U;
  }
  const bool cancel_breach = risk_.config().max_cancel_rate_ppm > 0 &&
                             orders >= risk_.config().cancel_min_samples &&
                             static_cast<WideInteger>(cancels) * 1000000 >
                                 static_cast<WideInteger>(orders) * risk_.config().max_cancel_rate_ppm;
  const bool reject_breach = risk_.config().max_reject_rate_ppm > 0 &&
                             orders >= risk_.config().reject_min_samples &&
                             static_cast<WideInteger>(rejects) * 1000000 >
                                 static_cast<WideInteger>(orders) * risk_.config().max_reject_rate_ppm;
  if (cancel_breach || reject_breach) {
    const std::string reason = cancel_breach ? "cancel rate limit breached" : "reject rate limit breached";
    if (!order.command.strategy_id.empty()) {
      lock("strategy", order.command.strategy_id, reason, timestamp_ns);
    } else if (!order.command.account_id.empty()) {
      lock("account", order.command.account_id, reason, timestamp_ns);
    } else {
      lock("global", "", reason, timestamp_ns);
    }
  }
}

NewOrderIntent Oms::intent_for(const Order& order) const {
  return make_intent(order.command, order.binding);
}

bool Oms::enqueue_report(const ExecutionReport& report) {
  const bool pushed = report_queue_.push(report);
  if (!pushed) {
    report_overflow_.store(true, std::memory_order_release);
  }
  return pushed;
}

bool Oms::enqueue_market(const MarketSnapshot& market) {
  const bool pushed = market_queue_.push(market);
  if (!pushed) {
    market_overflow_.store(true, std::memory_order_release);
  }
  return pushed;
}

std::size_t Oms::drain_reports(std::size_t maximum) {
  if (report_overflow_.exchange(false, std::memory_order_acq_rel)) {
    deferred_error_ = failure(ErrorCode::QueueFull, "execution report queue overflow");
    lock("global", "", deferred_error_.detail, 0);
  }
  return report_queue_.drain(
      [this](const ExecutionReport& report) {
        const Result result = apply(report);
        if (!result.ok()) {
          deferred_error_ = result;
        }
      },
      maximum);
}

Result Oms::apply(const MarketSnapshot& market) {
  if (market.instrument_id.empty() || market.receive_time_ns <= 0 || market.last_price <= 0 ||
      market.bid_price <= 0 || market.ask_price <= 0 || market.bid_price > market.ask_price ||
      market.bid_quantity < 0 || market.ask_quantity < 0 ||
      (market.replay && !risk_.config().allow_replay_market)) {
    lock("global", "", "invalid or forbidden market snapshot", market.receive_time_ns);
    return failure(ErrorCode::MarketError, "invalid or forbidden market snapshot");
  }
  const auto previous = state_.markets.find(market.instrument_id);
  if (previous != state_.markets.end() && previous->second.sequence >= 0 && market.sequence >= 0 &&
      market.sequence <= previous->second.sequence) {
    lock("global", "", "market sequence regression for " + market.instrument_id,
         market.receive_time_ns);
    return failure(ErrorCode::MarketError, "market sequence regression");
  }
  append_journal(market);
  state_.markets[market.instrument_id] = market;
  return {};
}

std::size_t Oms::drain_markets(std::size_t maximum) {
  if (market_overflow_.exchange(false, std::memory_order_acq_rel)) {
    deferred_error_ = failure(ErrorCode::QueueFull, "market queue overflow");
    lock("global", "", deferred_error_.detail, 0);
  }
  const std::size_t drained = market_queue_.drain(
      [this](const MarketSnapshot& market) {
        const Result result = apply(market);
        if (!result.ok()) {
          deferred_error_ = result;
        }
      },
      maximum);
  return drained;
}

Result Oms::take_deferred_error() {
  Result result;
  std::swap(result, deferred_error_);
  return result;
}

Result Oms::set_kill_switch(std::string scope, std::string key, bool enabled, std::string reason,
                            TimeNs timestamp_ns) {
  if (scope != "global" && scope != "account" && scope != "strategy") {
    return failure(ErrorCode::RiskRejected, "unknown kill-switch scope", RiskReason::InvalidField);
  }
  if (scope != "global" && key.empty()) {
    return failure(ErrorCode::RiskRejected, "kill-switch scope key is required", RiskReason::InvalidField);
  }
  const RiskControlEvent event{timestamp_ns, scope, key, enabled, reason};
  append_journal(event);
  if (scope == "global") {
    state_.kill_switch.global = enabled;
    state_.kill_switch.global_reason = enabled ? reason : std::string{};
  } else if (scope == "account") {
    if (enabled) {
      state_.kill_switch.accounts[key] = reason;
    } else {
      state_.kill_switch.accounts.erase(key);
    }
  } else if (enabled) {
    state_.kill_switch.strategies[key] = reason;
  } else {
    state_.kill_switch.strategies.erase(key);
  }
  return {};
}

Result Oms::set_risk_config(RiskConfig config) {
  if (recovering_) {
    return failure(ErrorCode::InvalidState, "risk configuration cannot change during recovery");
  }
  risk_ = risk_.with_config(std::move(config));
  return {};
}

void Oms::lock(std::string scope, std::string key, std::string reason, TimeNs timestamp_ns) {
  (void)set_kill_switch(std::move(scope), std::move(key), true, std::move(reason), timestamp_ns);
}

Result Oms::adopt_order(const BrokerOrder& external) {
  if (external.intent.order_id.empty() || external.intent.binding.order_ref.empty() ||
      !active(external.status) || state_.orders.contains(external.intent.order_id) ||
      external.cumulative_quantity < 0 || external.leaves_quantity < 0 ||
      external.cumulative_quantity + external.leaves_quantity != external.intent.quantity) {
    return failure(ErrorCode::InvalidState, "external order is not uniquely adoptable");
  }
  append_journal(external);
  Order order;
  order.command = NewOrderCommand{external.intent.command_id,
                                  external.intent.order_id,
                                  external.intent.instrument_id,
                                  external.intent.side,
                                  external.intent.price,
                                  external.intent.quantity,
                                  0,
                                  external.intent.owner_id,
                                  external.intent.account_id,
                                  external.intent.strategy_id,
                                  external.intent.offset,
                                  external.intent.time_in_force,
                                  external.intent.price_type,
                                  external.intent.market_instrument_id};
  order.status = external.status;
  order.cumulative_quantity = external.cumulative_quantity;
  order.binding = external.intent.binding;
  state_.orders.emplace(order.command.order_id, std::move(order));
  state_.reconcile_required.erase(external.intent.order_id);
  add_active(state_.orders.at(external.intent.order_id));
  return {};
}

Result Oms::apply_snapshot(const BrokerSnapshot& snapshot) {
  state_.snapshot_health["instruments"] = snapshot.instruments_status;
  state_.snapshot_health["margin"] = snapshot.margin_status;
  state_.snapshot_health["fee"] = snapshot.fee_status;
  state_.snapshot_health["funds"] = snapshot.funds_status;
  state_.snapshot_health["positions"] = snapshot.positions_status;
  state_.snapshot_health["orders"] = snapshot.orders_status;
  state_.snapshot_health["trades"] = snapshot.trades_status;
  if (!snapshot.complete()) {
    lock("global", "", "broker snapshot is incomplete: " + snapshot.error, 0);
    return failure(ErrorCode::SnapshotConflict, "broker snapshot is incomplete",
                   RiskReason::SnapshotIncomplete);
  }
  if (snapshot.generation < state_.broker_snapshot_generation) {
    return failure(ErrorCode::SnapshotConflict, "stale broker snapshot cannot roll back state");
  }

  std::map<std::string, const BrokerOrder*, std::less<>> external_by_id;
  for (const BrokerOrder& external : snapshot.orders) {
    if (external.intent.order_id.empty() || !external_by_id.emplace(external.intent.order_id, &external).second) {
      lock("global", "", "duplicate or unidentified broker order", 0);
      return failure(ErrorCode::SnapshotConflict, "duplicate or unidentified broker order");
    }
  }
  bool conflict = false;
  for (const BrokerOrder& external : snapshot.orders) {
    const auto local = state_.orders.find(external.intent.order_id);
    if (local == state_.orders.end()) {
      if (active(external.status)) {
        state_.reconcile_required.insert(external.intent.order_id);
        conflict = true;
      }
      continue;
    }
    const Order& order = local->second;
    if (order.command.instrument_id != external.intent.instrument_id ||
        order.command.side != external.intent.side || order.command.price != external.intent.price ||
        order.command.quantity != external.intent.quantity ||
        order.command.offset != external.intent.offset ||
        order.cumulative_quantity > external.cumulative_quantity) {
      state_.reconcile_required.insert(external.intent.order_id);
      conflict = true;
    }
  }
  for (const auto& [order_id, order] : state_.orders) {
    if (active(order.status) && !external_by_id.contains(order_id)) {
      state_.reconcile_required.insert(order_id);
      conflict = true;
    }
  }
  if (conflict) {
    lock("global", "", "broker snapshot conflicts with local orders", 0);
    return failure(ErrorCode::SnapshotConflict, "broker snapshot conflicts with local orders");
  }

  std::map<std::string, Quantity, std::less<>> cumulative;
  for (const auto& [order_id, order] : state_.orders) {
    cumulative.emplace(order_id, order.cumulative_quantity);
  }
  std::set<std::string, std::less<>> snapshot_trade_ids;
  for (const Trade& trade : snapshot.trades) {
    const std::string& identity = trade.trade_id.empty() ? trade.report_id : trade.trade_id;
    if (identity.empty() || trade.quantity <= 0 || trade.price <= 0 ||
        !snapshot_trade_ids.insert(identity).second) {
      lock("global", "", "invalid or duplicate snapshot trade", trade.timestamp_ns);
      return failure(ErrorCode::SnapshotConflict, "invalid or duplicate snapshot trade");
    }
    const auto local = state_.orders.find(trade.order_id);
    if (local == state_.orders.end()) {
      lock("global", "", "snapshot trade references an unknown order", trade.timestamp_ns);
      return failure(ErrorCode::SnapshotConflict, "snapshot trade references an unknown order");
    }
    const bool already_applied = trade_index_.contains(identity);
    if (already_applied) {
      continue;
    }
    Quantity& expected = cumulative.at(trade.order_id);
    if (!addition_fits(expected, trade.quantity) || expected + trade.quantity >
                                                        local->second.command.quantity) {
      lock("global", "", "snapshot trades are out of order or excessive", trade.timestamp_ns);
      return failure(ErrorCode::SnapshotConflict, "snapshot trades are out of order or excessive");
    }
    expected += trade.quantity;
  }
  for (const BrokerOrder& external : snapshot.orders) {
    if (cumulative.at(external.intent.order_id) != external.cumulative_quantity) {
      lock("global", "", "snapshot trades do not explain order cumulative quantity", 0);
      return failure(ErrorCode::SnapshotConflict,
                     "snapshot trades do not explain order cumulative quantity");
    }
  }

  append_journal(snapshot);
  for (const Trade& trade : snapshot.trades) {
    const auto local = state_.orders.find(trade.order_id);
    if (local == state_.orders.end()) {
      lock("global", "", "snapshot trade references an unknown order", trade.timestamp_ns);
      return failure(ErrorCode::SnapshotConflict, "snapshot trade references an unknown order");
    }
    const Order& order = local->second;
    ExecutionReport report;
    report.report_id = trade.report_id;
    report.order_id = trade.order_id;
    report.type = ReportType::Trade;
    report.cumulative_quantity = order.cumulative_quantity + trade.quantity;
    report.leaves_quantity = order.command.quantity - report.cumulative_quantity;
    report.last_quantity = trade.quantity;
    report.last_price = trade.price;
    report.timestamp_ns = trade.timestamp_ns;
    report.trade_id = trade.trade_id;
    const Result applied = apply_report(report);
    if (!applied.ok() && !applied.duplicate) {
      lock("global", "", "snapshot trade application failed", trade.timestamp_ns);
      return failure(ErrorCode::SnapshotConflict, "snapshot trade application failed");
    }
  }

  const Account previous_account = state_.account;
  state_.account = snapshot.account;
  state_.account.buy_reserved = previous_account.buy_reserved;
  state_.account.margin_reserved = previous_account.margin_reserved;
  state_.account.fee_reserved = previous_account.fee_reserved;
  for (auto& [instrument_id, position] : state_.account.positions) {
    const auto previous = previous_account.positions.find(instrument_id);
    if (previous == previous_account.positions.end()) {
      continue;
    }
    position.long_today.close_reserved = previous->second.long_today.close_reserved;
    position.long_yesterday.close_reserved = previous->second.long_yesterday.close_reserved;
    position.short_today.close_reserved = previous->second.short_today.close_reserved;
    position.short_yesterday.close_reserved = previous->second.short_yesterday.close_reserved;
  }
  state_.account.snapshot_generation = snapshot.generation;
  state_.broker_snapshot_generation = snapshot.generation;
  state_.trading_day = snapshot.trading_day;

  for (const BrokerOrder& external : snapshot.orders) {
    Order& order = state_.orders.at(external.intent.order_id);
    order.binding = external.intent.binding;
    if (terminal(order.status)) {
      continue;
    }
    if (terminal(external.status)) {
      release_reservation(order);
    }
    order.status = external.status;
    order.cumulative_quantity = external.cumulative_quantity;
    state_.reconcile_required.erase(order.command.order_id);
  }
  return {};
}

const Order* Oms::find_order(std::string_view order_id) const {
  const auto it = state_.orders.find(order_id);
  return it == state_.orders.end() ? nullptr : &it->second;
}

void Oms::reserve_state(std::size_t orders, std::size_t trades) {
  state_.outcomes.reserve(orders);
  state_.trades.reserve(trades);
  if (!retain_reports_) {
    report_id_hashes_.reserve(orders * 2 + 1024);
  }
}

void Oms::set_retain_reports(bool enabled) {
  retain_reports_ = enabled;
  report_id_hashes_.clear();
  if (!enabled) {
    report_id_hashes_.reserve(state_.reports.size() * 2 + 1024);
    for (const auto& [report_id, report] : state_.reports) {
      (void)report;
      report_id_hashes_.insert(std::hash<std::string_view>{}(report_id));
    }
  }
}

void Oms::flush() {
  if (journal_) {
    journal_->flush();
  }
}

std::vector<NewOrderIntent> Oms::open_intents() const {
  std::vector<NewOrderIntent> intents;
  for (const auto& [order_id, order] : state_.orders) {
    (void)order_id;
    if (active(order.status)) {
      intents.push_back(intent_for(order));
    }
  }
  return intents;
}

void Oms::reconcile_with_gateway() {
  const OpenOrderQueryResult external = gateway_.query_open_orders();
  state_.snapshot_health["orders"] = external.status;
  if (!external.complete()) {
    for (const auto& [order_id, order] : state_.orders) {
      if (active(order.status)) {
        state_.reconcile_required.insert(order_id);
      }
    }
    lock("global", "", "open-order query is incomplete: " + external.error, 0);
    return;
  }
  std::map<std::string, const BrokerOrder*, std::less<>> external_by_id;
  for (const auto& order : external.orders) {
    if (!external_by_id.emplace(order.intent.order_id, &order).second) {
      lock("global", "", "duplicate external order identity", 0);
      return;
    }
  }
  for (const auto& [order_id, order] : state_.orders) {
    if (!active(order.status)) {
      continue;
    }
    const auto found = external_by_id.find(order_id);
    if (found == external_by_id.end() || found->second->intent != intent_for(order)) {
      state_.reconcile_required.insert(order_id);
      lock("global", "", "local active order is absent or different at broker", 0);
    } else {
      state_.reconcile_required.erase(order_id);
    }
  }
  for (const auto& [order_id, order] : external_by_id) {
    if (!state_.orders.contains(order_id) && active(order->status)) {
      state_.reconcile_required.insert(order_id);
      lock("global", "", "external active order requires explicit adoption", 0);
    }
  }
}

void Oms::rebuild_derived() {
  state_.active_orders.clear();
  state_.active_prices.clear();
  state_.exposure.clear();
  for (auto& [order_id, order] : state_.orders) {
    (void)order_id;
    if (active(order.status)) {
      add_active(order);
    }
  }
}

Result Oms::replay(const JournalRecord& record) {
  return std::visit([this](const auto& payload) -> Result {
    using Payload = std::decay_t<decltype(payload)>;
    if constexpr (std::is_same_v<Payload, ExecutionReport>) {
      return apply_report(payload);
    } else if constexpr (std::is_same_v<Payload, RiskPlan>) {
      apply_risk_plan(payload);
      return payload.result;
    } else if constexpr (std::is_same_v<Payload, CommandRecord>) {
      if (!state_.commands.emplace(command_id(payload.command), payload).second) {
        return failure(ErrorCode::CommandConflict, "duplicate replayed command");
      }
      if (const auto* cancel = std::get_if<CancelOrderCommand>(&payload.command);
          cancel != nullptr && payload.result.ok()) {
        const auto order = state_.orders.find(cancel->order_id);
        if (order == state_.orders.end()) {
          return failure(ErrorCode::UnknownOrder, "replayed cancel has no order");
        }
        order->second.status = OrderStatus::PendingCancel;
        record_outcome(order->second, cancel->timestamp_ns, false, true, false);
      }
      return payload.result;
    } else if constexpr (std::is_same_v<Payload, GatewayResult>) {
      if (payload.accepted) {
        return {};
      }
      const auto order = state_.orders.find(payload.order_id);
      if (order == state_.orders.end()) {
        return failure(ErrorCode::UnknownOrder, "gateway result has no order");
      }
      const auto command = state_.commands.find(payload.command_id);
      if (command != state_.commands.end() &&
          std::holds_alternative<CancelOrderCommand>(command->second.command)) {
        order->second.status = order->second.cumulative_quantity > 0 ? OrderStatus::PartiallyFilled
                                                                     : OrderStatus::Accepted;
        command->second.result = failure(ErrorCode::GatewayUnavailable, payload.detail);
      } else {
        release_reservation(order->second);
        order->second.status = OrderStatus::Rejected;
        if (command != state_.commands.end()) {
          command->second.result = failure(ErrorCode::GatewayUnavailable, payload.detail);
        }
      }
      return {};
    } else if constexpr (std::is_same_v<Payload, MarketSnapshot>) {
      return apply(payload);
    } else if constexpr (std::is_same_v<Payload, RiskControlEvent>) {
      if (payload.scope == "global") {
        state_.kill_switch.global = payload.enabled;
        state_.kill_switch.global_reason = payload.enabled ? payload.reason : std::string{};
      } else if (payload.scope == "account") {
        if (payload.enabled) {
          state_.kill_switch.accounts[payload.key] = payload.reason;
        } else {
          state_.kill_switch.accounts.erase(payload.key);
        }
      } else if (payload.scope == "strategy") {
        if (payload.enabled) {
          state_.kill_switch.strategies[payload.key] = payload.reason;
        } else {
          state_.kill_switch.strategies.erase(payload.key);
        }
      }
      return {};
    } else if constexpr (std::is_same_v<Payload, BrokerOrder>) {
      return adopt_order(payload);
    } else if constexpr (std::is_same_v<Payload, BrokerSnapshot>) {
      return apply_snapshot(payload);
    } else if constexpr (std::is_same_v<Payload, NewOrderCommand>) {
      return submit_new(payload);
    } else {
      return submit_cancel(payload);
    }
  }, record.payload);
}

void Oms::restore(const OmsState* snapshot, const std::vector<JournalRecord>& records,
                  bool reconcile) {
  const Account initial = state_.account;
  state_ = snapshot == nullptr ? OmsState{} : *snapshot;
  if (snapshot == nullptr) {
    state_.account = initial;
  }
  report_id_hashes_.clear();
  if (!retain_reports_) {
    report_id_hashes_.reserve(state_.reports.size() * 2 + 1024);
    for (const auto& [report_id, report] : state_.reports) {
      (void)report;
      report_id_hashes_.insert(std::hash<std::string_view>{}(report_id));
    }
  }
  trade_index_.clear();
  for (std::size_t index = 0; index < state_.trades.size(); ++index) {
    const Trade& trade = state_.trades[index];
    if (trade.trade_id.empty() || !trade_index_.emplace(trade.trade_id, index).second) {
      throw std::runtime_error("snapshot contains an empty or duplicate trade id");
    }
  }
  (void)report_queue_.drain([](const ExecutionReport&) {});
  (void)market_queue_.drain([](const MarketSnapshot&) {});
  recovering_ = true;
  try {
    for (const auto& record : records) {
      if (record.sequence <= state_.journal_sequence) {
        continue;
      }
      if (record.sequence != state_.journal_sequence + 1) {
        throw std::runtime_error("journal suffix is not contiguous with the snapshot");
      }
      const Result result = replay(record);
      if (!result.ok() && result.code != ErrorCode::RiskRejected &&
          result.code != ErrorCode::CommandConflict && result.code != ErrorCode::UnknownOrder &&
          result.code != ErrorCode::InvalidState && result.code != ErrorCode::InvalidReport) {
        throw std::runtime_error("cannot replay journal record " + std::to_string(record.sequence) +
                                 ": " + result.detail);
      }
      state_.journal_sequence = record.sequence;
    }
    recovering_ = false;
  } catch (...) {
    recovering_ = false;
    throw;
  }
  rebuild_derived();
  if (reconcile) {
    reconcile_with_gateway();
  }
}

std::unique_ptr<Oms> recover_oms(RiskEngine risk, TradeGateway& gateway,
                                 const std::filesystem::path& journal_path,
                                 const std::filesystem::path& snapshot_path,
                                 std::unique_ptr<Journal> new_journal,
                                 Account initial_account, bool reconcile) {
  std::optional<OmsState> snapshot;
  if (!snapshot_path.empty() && std::filesystem::exists(snapshot_path) &&
      std::filesystem::file_size(snapshot_path) != 0) {
    snapshot = read_snapshot(snapshot_path);
  }
  JournalLoadResult loaded;
  if (!journal_path.empty() && std::filesystem::exists(journal_path)) {
    loaded = load_journal(journal_path);
  }
  auto oms = std::make_unique<Oms>(std::move(risk), gateway, std::move(initial_account),
                                   std::move(new_journal));
  oms->restore(snapshot ? &*snapshot : nullptr, loaded.records, reconcile);
  return oms;
}

}  // namespace oms
