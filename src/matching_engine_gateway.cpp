#include "oms/matching_engine_gateway.h"

#include <algorithm>
#include <limits>
#include <string_view>

namespace oms {
namespace {

std::uint64_t stable_id(std::string_view value) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const char byte : value) {
    hash ^= static_cast<unsigned char>(byte);
    hash *= 1099511628211ULL;
  }
  return hash;
}

OrderStatus convert_status(sim::OrderStatus status) {
  switch (status) {
    case sim::OrderStatus::Accepted: return OrderStatus::Accepted;
    case sim::OrderStatus::PartiallyFilled: return OrderStatus::PartiallyFilled;
    case sim::OrderStatus::Filled: return OrderStatus::Filled;
    case sim::OrderStatus::Canceled: return OrderStatus::Canceled;
    case sim::OrderStatus::Rejected: return OrderStatus::Rejected;
  }
  return OrderStatus::Rejected;
}

}  // namespace

MatchingEngineGateway::MatchingEngineGateway(std::vector<Instrument> instruments) {
  std::sort(instruments.begin(), instruments.end(), [](const Instrument& left, const Instrument& right) {
    return left.id < right.id;
  });
  sim::InstrumentId numeric_id = 1;
  for (const auto& instrument : instruments) {
    if (instruments_.contains(instrument.id)) {
      continue;
    }
    sim::Instrument converted;
    converted.id = numeric_id;
    converted.tick_size = instrument.tick_size;
    converted.lot_size = instrument.lot_size;
    converted.volume_multiple = instrument.volume_multiple;
    if (book_.add_instrument(converted)) {
      instruments_.emplace(instrument.id, numeric_id);
      ++numeric_id;
    }
  }
}

bool MatchingEngineGateway::connect() {
  if (connected_) {
    return true;
  }
  connected_ = true;
  ExecutionReport report;
  report.report_id = "p3-session-" + std::to_string(++next_report_id_);
  report.type = ReportType::SessionConnected;
  report.timestamp_ns = next_time_ns_++;
  if (handler_) {
    handler_(report);
  }
  return true;
}

void MatchingEngineGateway::disconnect() {
  if (!connected_) {
    return;
  }
  connected_ = false;
  ExecutionReport report;
  report.report_id = "p3-session-" + std::to_string(++next_report_id_);
  report.type = ReportType::SessionDisconnected;
  report.timestamp_ns = next_time_ns_++;
  if (handler_) {
    handler_(report);
  }
}

sim::NewOrder MatchingEngineGateway::convert(const NewOrderIntent& intent, sim::OrderId numeric_id) {
  sim::NewOrder command;
  command.event_time_ns = next_time_ns_++;
  command.order_id = numeric_id;
  command.instrument_id = instruments_.at(intent.instrument_id);
  command.owner_id = stable_id(intent.owner_id);
  command.strategy_id = stable_id(intent.strategy_id);
  command.side = intent.side == Side::Buy ? sim::Side::Buy : sim::Side::Sell;
  command.type = intent.price_type == OrderPriceType::Counterparty ? sim::OrderType::Market
                                                                   : sim::OrderType::Limit;
  command.tif = intent.time_in_force == TimeInForce::IOC ? sim::TimeInForce::IOC : sim::TimeInForce::GFD;
  command.price = command.type == sim::OrderType::Market ? 0 : intent.price;
  command.quantity = intent.quantity;
  return command;
}

bool MatchingEngineGateway::send_new(const NewOrderIntent& intent) {
  if (!connected_ || bindings_.contains(intent.order_id) || !instruments_.contains(intent.instrument_id)) {
    return false;
  }
  const sim::OrderId numeric_id = next_order_id_++;
  MatchingEngineOrderBinding binding{intent.order_id, numeric_id, intent};
  bindings_.emplace(intent.order_id, binding);
  order_names_.emplace(numeric_id, intent.order_id);
  BrokerOrder open;
  open.intent = intent;
  open.leaves_quantity = intent.quantity;
  open_orders_.emplace(intent.order_id, open);
  const auto command = convert(intent, numeric_id);
  handle(book_.submit(command));
  return true;
}

bool MatchingEngineGateway::send_cancel(const CancelOrderIntent& intent) {
  if (!connected_) {
    return false;
  }
  const auto binding = bindings_.find(intent.order_id);
  if (binding == bindings_.end()) {
    ExecutionReport report;
    report.report_id = "p3-cancel-unknown-" + std::to_string(++next_report_id_);
    report.order_id = intent.order_id;
    report.type = ReportType::CancelRejected;
    report.timestamp_ns = next_time_ns_++;
    report.text = "unknown order";
    if (handler_) {
      handler_(report);
    }
    return true;
  }
  handle(book_.cancel(sim::CancelOrder{next_time_ns_++, binding->second.numeric_id}));
  return true;
}

ExecutionReport MatchingEngineGateway::base_report(const sim::Event& event, sim::OrderId numeric_id) const {
  ExecutionReport report;
  report.report_id = "p3-" + std::to_string(event.event_seq) + "-" + std::to_string(numeric_id);
  report.order_id = order_names_.at(numeric_id);
  report.timestamp_ns = event.event_time_ns;
  report.cumulative_quantity = event.cumulative_quantity;
  report.leaves_quantity = event.leaves_quantity;
  report.text = sim::to_string(event.reject_reason);
  return report;
}

void MatchingEngineGateway::handle(const std::vector<sim::Event>& events) {
  for (const auto& event : events) {
    if (event.type == sim::EventType::Trade) {
      const auto& trade = event.trade;
      const sim::OrderId ids[] = {trade.buy_order_id, trade.sell_order_id};
      for (const sim::OrderId id : ids) {
        if (!order_names_.contains(id)) {
          continue;
        }
        auto report = base_report(event, id);
        report.type = ReportType::Trade;
        report.last_quantity = trade.quantity;
        report.last_price = trade.price;
        report.trade_id = "p3-trade-" + std::to_string(trade.trade_id);
        if (id == trade.buy_order_id) {
          report.cumulative_quantity = trade.buy_cumulative_quantity;
          report.leaves_quantity = trade.buy_leaves_quantity;
        } else {
          report.cumulative_quantity = trade.sell_cumulative_quantity;
          report.leaves_quantity = trade.sell_leaves_quantity;
        }
        emit(report, id);
      }
      continue;
    }
    if (!order_names_.contains(event.order_id)) {
      continue;
    }
    auto report = base_report(event, event.order_id);
    switch (event.type) {
      case sim::EventType::Accepted: report.type = ReportType::Accepted; break;
      case sim::EventType::Rejected: report.type = ReportType::Rejected; break;
      case sim::EventType::Canceled: report.type = ReportType::Canceled; report.leaves_quantity = 0; break;
      case sim::EventType::CancelRejected: report.type = ReportType::CancelRejected; break;
      default: continue;
    }
    emit(report, event.order_id);
  }
}

void MatchingEngineGateway::emit(const ExecutionReport& report, sim::OrderId numeric_id) {
  if (numeric_id != 0 && order_names_.contains(numeric_id)) {
    const auto& name = order_names_.at(numeric_id);
    const auto open = open_orders_.find(name);
    if (open != open_orders_.end()) {
      open->second.cumulative_quantity = report.cumulative_quantity;
      open->second.leaves_quantity = report.leaves_quantity;
      if (report.type == ReportType::Trade) {
        open->second.status = report.leaves_quantity == 0 ? OrderStatus::Filled
                                                          : OrderStatus::PartiallyFilled;
      } else if (report.type == ReportType::Accepted) {
        open->second.status = OrderStatus::Accepted;
      } else if (report.type == ReportType::Canceled) {
        open->second.status = OrderStatus::Canceled;
      } else if (report.type == ReportType::Rejected) {
        open->second.status = OrderStatus::Rejected;
      }
    }
  }
  if (handler_) {
    handler_(report);
  }
  if (report.type == ReportType::Rejected || report.type == ReportType::Canceled ||
      (report.type == ReportType::Trade && report.leaves_quantity == 0)) {
    open_orders_.erase(report.order_id);
  }
}

void MatchingEngineGateway::submit_external(const sim::NewOrder& order) {
  handle(book_.submit(order));
  if (order.event_time_ns >= next_time_ns_ &&
      order.event_time_ns < std::numeric_limits<sim::TimeNs>::max()) {
    next_time_ns_ = order.event_time_ns + 1;
  }
}

bool MatchingEngineGateway::on_market(const MarketSnapshot& market) {
  if (!connected_ || !instruments_.contains(market.instrument_id)) {
    return false;
  }
  const sim::TimeNs event_time = std::max(market.exchange_time_ns, market.receive_time_ns);
  if (event_time <= 0 || event_time == std::numeric_limits<sim::TimeNs>::max()) {
    return false;
  }
  const sim::InstrumentId instrument = instruments_.at(market.instrument_id);
  const auto provide_liquidity = [&](sim::Side side, sim::Price price, sim::Quantity quantity) {
    if (price <= 0 || quantity <= 0 || next_external_order_id_ == 0) {
      return;
    }
    sim::NewOrder external;
    external.event_time_ns = event_time;
    external.order_id = next_external_order_id_--;
    external.instrument_id = instrument;
    external.owner_id = stable_id("external-liquidity");
    external.strategy_id = stable_id("external-liquidity");
    external.side = side;
    external.type = sim::OrderType::Limit;
    external.tif = sim::TimeInForce::IOC;
    external.price = price;
    external.quantity = quantity;
    submit_external(external);
  };
  // A marketable external sell can fill our resting bids; an external buy can
  // fill our resting offers. IOC prevents synthetic liquidity from accumulating.
  provide_liquidity(sim::Side::Sell, market.ask_price, market.ask_quantity);
  provide_liquidity(sim::Side::Buy, market.bid_price, market.bid_quantity);
  return true;
}

OpenOrderQueryResult MatchingEngineGateway::query_open_orders() {
  OpenOrderQueryResult result;
  result.status = QueryStatus::Complete;
  for (const auto& [order_id, order] : open_orders_) {
    (void)order_id;
    result.orders.push_back(order);
  }
  return result;
}

MatchingEngineGatewayState MatchingEngineGateway::capture_state() const {
  MatchingEngineGatewayState state;
  state.book = book_.capture_snapshot();
  state.next_order_id = next_order_id_;
  state.next_external_order_id = next_external_order_id_;
  state.next_report_id = next_report_id_;
  state.next_time_ns = next_time_ns_;
  state.connected = connected_;
  for (const auto& [name, binding] : bindings_) {
    (void)name;
    state.bindings.push_back(binding);
  }
  std::sort(state.bindings.begin(), state.bindings.end(), [](const auto& left, const auto& right) {
    return left.numeric_id < right.numeric_id;
  });
  return state;
}

void MatchingEngineGateway::rebuild_open_orders() {
  open_orders_.clear();
  for (const auto& [name, instrument_id] : instruments_) {
    (void)name;
    for (const auto& order : book_.open_orders(instrument_id)) {
      const auto binding = std::find_if(bindings_.begin(), bindings_.end(), [&](const auto& item) {
        return item.second.numeric_id == order.command.order_id;
      });
      if (binding == bindings_.end()) {
        continue;
      }
      BrokerOrder open;
      open.intent = binding->second.intent;
      open.status = convert_status(order.status);
      open.cumulative_quantity = order.filled_quantity;
      open.leaves_quantity = order.leaves_quantity;
      open_orders_.emplace(binding->first, std::move(open));
    }
  }
}

bool MatchingEngineGateway::restore_state(const MatchingEngineGatewayState& state, std::string* error) {
  sim::FullBook restored;
  if (!sim::FullBook::restore_snapshot(state.book, restored, error)) {
    return false;
  }
  std::map<std::string, MatchingEngineOrderBinding, std::less<>> bindings;
  std::map<sim::OrderId, std::string> names;
  for (const auto& binding : state.bindings) {
    if (binding.numeric_id == 0 || bindings.contains(binding.order_id) ||
        names.contains(binding.numeric_id)) {
      if (error != nullptr) *error = "duplicate gateway order binding";
      return false;
    }
    bindings.emplace(binding.order_id, binding);
    names.emplace(binding.numeric_id, binding.order_id);
  }
  book_ = std::move(restored);
  bindings_ = std::move(bindings);
  order_names_ = std::move(names);
  next_order_id_ = state.next_order_id;
  next_external_order_id_ = state.next_external_order_id;
  next_report_id_ = state.next_report_id;
  next_time_ns_ = state.next_time_ns;
  connected_ = state.connected;
  rebuild_open_orders();
  return true;
}

}  // namespace oms
