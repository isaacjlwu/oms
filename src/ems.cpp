#include "oms/ems.h"

#include "oms/ems_store.h"
#include "oms/oms.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

constexpr std::size_t kMaxSlices = 10000;
constexpr std::uint32_t kPpmScale = 1000000;

Result failure(ErrorCode code, std::string detail, RiskReason risk = RiskReason::None) {
  return Result{code, risk, false, std::move(detail)};
}

}  // namespace

const char* to_string(AlgoType algo) {
  switch (algo) {
    case AlgoType::Twap:
      return "Twap";
    case AlgoType::Vwap:
      return "Vwap";
    case AlgoType::Pov:
      return "Pov";
    case AlgoType::Iceberg:
      return "Iceberg";
  }
  return "Unknown";
}

const char* to_string(ParentStatus status) {
  switch (status) {
    case ParentStatus::Pending:
      return "Pending";
    case ParentStatus::Running:
      return "Running";
    case ParentStatus::Completed:
      return "Completed";
    case ParentStatus::Canceled:
      return "Canceled";
    case ParentStatus::Expired:
      return "Expired";
    case ParentStatus::Failed:
      return "Failed";
  }
  return "Unknown";
}

Ems::Ems(Oms& oms) : oms_(oms) {}

Ems::Ems(Oms& oms, EmsStore& store) : oms_(oms), store_(&store) {}

bool Ems::persist(const ParentOrderState& parent) {
  if (store_ == nullptr) {
    return true;
  }
  if (!store_->save(parent, store_error_)) {
    return false;
  }
  store_error_.clear();
  return true;
}

bool Ems::recover_from_store(std::string& error) {
  if (store_ == nullptr) {
    error = "no EMS shared-memory store is attached";
    return false;
  }
  if (!parents_.empty()) {
    error = "EMS recovery requires an empty parent set";
    return false;
  }
  std::vector<ParentOrderState> states;
  if (!store_->load(states, error)) {
    return false;
  }
  for (ParentOrderState& state : states) {
    if (!build_schedule(state)) {
      error = "recovered parent " + state.request.parent_id + " has an invalid schedule: " +
              state.stop_reason;
      return false;
    }
    if (!parents_.emplace(state.request.parent_id, std::move(state)).second) {
      error = "duplicate recovered parent id";
      return false;
    }
  }
  return true;
}

bool Ems::persist_all(std::string& error) {
  if (store_ == nullptr) {
    error = "no EMS shared-memory store is attached";
    return false;
  }
  for (const auto& [parent_id, parent] : parents_) {
    (void)parent_id;
    if (!store_->save(parent, error)) {
      return false;
    }
  }
  return true;
}

EmsResult Ems::submit(const ParentOrderRequest& request, TimeNs now_ns) {
  (void)now_ns;
  EmsResult result;
  result.parent_id = request.parent_id;
  const auto reject = [&result](std::string detail) {
    result.result = failure(ErrorCode::RiskRejected, std::move(detail), RiskReason::InvalidField);
    return result;
  };

  if (request.parent_id.empty() || request.instrument_id.empty()) {
    return reject("parent_id and instrument_id are required");
  }
  if (parents_.contains(request.parent_id)) {
    result.result = failure(ErrorCode::CommandConflict, "parent id already exists");
    return result;
  }
  if (request.quantity <= 0) {
    return reject("quantity must be positive");
  }
  if (request.child_quantity < 0 || request.limit_price < 0) {
    return reject("child_quantity and limit_price must not be negative");
  }
  if (request.end_ns != 0 && request.end_ns < request.start_ns) {
    return reject("end_ns must not precede start_ns");
  }
  if (request.algo == AlgoType::Iceberg) {
    if (request.child_quantity <= 0 || request.child_quantity > request.quantity) {
      return reject("iceberg display quantity must be within the parent quantity");
    }
  }
  if (request.algo == AlgoType::Pov) {
    if (request.participation_ppm == 0 || request.participation_ppm > kPpmScale) {
      return reject("participation_ppm must be within (0, 1000000]");
    }
  }
  if (request.algo == AlgoType::Vwap && request.slice_count > 0 &&
      !request.volume_profile.empty() && request.volume_profile.size() != request.slice_count) {
    return reject("volume profile size must match slice_count");
  }

  ParentOrderState parent;
  parent.request = request;
  if (!build_schedule(parent)) {
    return reject(parent.stop_reason);
  }
  parent.next_due_ns = parent.slice_times.empty() ? request.start_ns : parent.slice_times.front();
  auto inserted = parents_.emplace(request.parent_id, std::move(parent));
  if (store_ != nullptr && !persist(inserted.first->second)) {
    const std::string detail = store_error_;
    parents_.erase(inserted.first);
    result.result = failure(ErrorCode::JournalError, "cannot persist EMS parent: " + detail);
  }
  return result;
}

bool Ems::build_schedule(ParentOrderState& parent) {
  const ParentOrderRequest& request = parent.request;
  parent.slice_times.clear();
  parent.slice_quantities.clear();
  if (request.algo == AlgoType::Pov || request.algo == AlgoType::Iceberg) {
    return true;
  }

  std::size_t slices = request.slice_count;
  if (slices == 0) {
    if (request.algo == AlgoType::Vwap && !request.volume_profile.empty()) {
      slices = request.volume_profile.size();
    } else if (request.child_quantity > 0) {
      const WideInteger derived =
          (static_cast<WideInteger>(request.quantity) + request.child_quantity - 1) /
          request.child_quantity;
      slices = static_cast<std::size_t>(derived);
    } else if (request.slice_interval_ns > 0 && request.end_ns > request.start_ns) {
      slices = static_cast<std::size_t>((request.end_ns - request.start_ns) /
                                        request.slice_interval_ns) +
               1;
    } else {
      slices = 1;
    }
  }
  if (slices == 0 || slices > kMaxSlices) {
    parent.stop_reason = "slice count is outside the supported range";
    return false;
  }
  if (request.algo == AlgoType::Vwap && !request.volume_profile.empty() &&
      request.volume_profile.size() != slices) {
    parent.stop_reason = "volume profile size must match the derived slice count";
    return false;
  }

  parent.slice_times.assign(slices, request.start_ns);
  if (slices > 1 && request.end_ns > request.start_ns) {
    const WideInteger span = static_cast<WideInteger>(request.end_ns) - request.start_ns;
    for (std::size_t index = 0; index < slices; ++index) {
      const WideInteger offset =
          span * static_cast<WideInteger>(index) / static_cast<WideInteger>(slices);
      parent.slice_times[index] = request.start_ns + static_cast<TimeNs>(offset);
    }
  }

  parent.slice_quantities.assign(slices, 0);
  WideInteger assigned = 0;
  if (request.algo == AlgoType::Vwap && !request.volume_profile.empty()) {
    WideInteger weight_sum = 0;
    for (const std::uint32_t weight : request.volume_profile) {
      weight_sum += weight;
    }
    if (weight_sum <= 0) {
      parent.stop_reason = "volume profile weights must not all be zero";
      return false;
    }
    for (std::size_t index = 0; index + 1 < slices; ++index) {
      const WideInteger quantity = static_cast<WideInteger>(request.quantity) *
                                   request.volume_profile[index] / weight_sum;
      parent.slice_quantities[index] = static_cast<Quantity>(quantity);
      assigned += quantity;
    }
  } else {
    const Quantity base = request.quantity / static_cast<Quantity>(slices);
    for (std::size_t index = 0; index + 1 < slices; ++index) {
      parent.slice_quantities[index] = base;
      assigned += base;
    }
  }
  const WideInteger remainder = static_cast<WideInteger>(request.quantity) - assigned;
  if (remainder < 0 || remainder > std::numeric_limits<Quantity>::max()) {
    parent.stop_reason = "slice quantities overflow";
    return false;
  }
  parent.slice_quantities.back() = static_cast<Quantity>(remainder);
  return true;
}

std::optional<Price> Ems::passive_price(const ParentOrderRequest& request) const {
  Price candidate = 0;
  const auto market = markets_.find(request.instrument_id);
  if (market != markets_.end()) {
    if (request.side == Side::Buy) {
      candidate = market->second.bid_price > 0 ? market->second.bid_price : market->second.ask_price;
    } else {
      candidate = market->second.ask_price > 0 ? market->second.ask_price : market->second.bid_price;
    }
    if (candidate > 0) {
      candidate += request.price_offset;
    }
  } else if (request.limit_price > 0) {
    candidate = request.limit_price;
  }
  if (candidate <= 0) {
    return std::nullopt;
  }
  if (request.limit_price > 0) {
    candidate = request.side == Side::Buy ? std::min(candidate, request.limit_price)
                                          : std::max(candidate, request.limit_price);
  }
  if (candidate <= 0) {
    return std::nullopt;
  }
  return candidate;
}

void Ems::reconcile_child(ParentOrderState& parent) {
  if (parent.active_child_id.empty()) {
    return;
  }
  bool changed = false;
  const Order* child = oms_.find_order(parent.active_child_id);
  if (child == nullptr) {
    parent.active_child_id.clear();
    parent.active_child_reported = 0;
    (void)persist(parent);
    return;
  }
  if (child->cumulative_quantity > parent.active_child_reported) {
    parent.filled_quantity += child->cumulative_quantity - parent.active_child_reported;
    parent.active_child_reported = child->cumulative_quantity;
    changed = true;
  }
  if (!terminal(child->status)) {
    if (changed) {
      (void)persist(parent);
    }
    return;
  }
  if (child->status == OrderStatus::Rejected && parent.status != ParentStatus::Canceled) {
    parent.status = ParentStatus::Failed;
    parent.stop_reason = "child order was rejected";
  }
  parent.active_child_id.clear();
  parent.active_child_reported = 0;
  (void)persist(parent);
}

Result Ems::send_child(ParentOrderState& parent, Quantity quantity, TimeNs now_ns) {
  const ParentOrderRequest& request = parent.request;
  const auto price = passive_price(request);
  if (!price) {
    return failure(ErrorCode::MarketError, "no market or limit price is available");
  }
  const std::string child_id =
      request.parent_id + "#" + std::to_string(parent.child_sequence + 1);
  NewOrderCommand command;
  command.command_id = "ems:" + child_id;
  command.order_id = child_id;
  command.instrument_id = request.instrument_id;
  command.side = request.side;
  command.price = *price;
  command.quantity = quantity;
  command.timestamp_ns = now_ns;
  command.owner_id = request.owner_id;
  command.account_id = request.account_id;
  command.strategy_id = request.strategy_id;
  command.offset = request.offset;
  command.time_in_force = request.time_in_force;
  command.price_type = OrderPriceType::Limit;
  command.market_instrument_id =
      request.market_instrument_id.empty() ? request.instrument_id : request.market_instrument_id;

  const Result result = oms_.submit(command);
  if (result.ok()) {
    ++parent.child_sequence;
    parent.sent_quantity += quantity;
    parent.active_child_id = child_id;
    parent.active_child_reported = 0;
    (void)persist(parent);
  }
  return result;
}

void Ems::finalize(ParentOrderState& parent, TimeNs now_ns) {
  if (parent.status == ParentStatus::Completed || parent.status == ParentStatus::Canceled ||
      parent.status == ParentStatus::Failed || parent.status == ParentStatus::Expired) {
    return;
  }
  if (parent.filled_quantity >= parent.request.quantity) {
    parent.status = ParentStatus::Completed;
    (void)persist(parent);
    return;
  }
  if (!parent.active_child_id.empty()) {
    return;
  }
  if ((parent.request.algo == AlgoType::Twap || parent.request.algo == AlgoType::Vwap) &&
      parent.next_slice >= parent.slice_quantities.size()) {
    parent.status = ParentStatus::Expired;
    parent.stop_reason = "all slices were sent before the parent was filled";
    (void)persist(parent);
    return;
  }
  if (parent.request.end_ns > 0 && now_ns > parent.request.end_ns) {
    parent.status = ParentStatus::Expired;
    parent.stop_reason = "end time reached before the parent was filled";
    (void)persist(parent);
  }
}

std::vector<EmsResult> Ems::on_timer(TimeNs now_ns, Quantity market_volume_delta) {
  std::vector<EmsResult> results;
  const Quantity volume_delta = market_volume_delta > 0 ? market_volume_delta : 0;
  for (auto& [parent_id, parent] : parents_) {
    if (parent.status == ParentStatus::Completed || parent.status == ParentStatus::Canceled ||
        parent.status == ParentStatus::Failed || parent.status == ParentStatus::Expired) {
      continue;
    }
    reconcile_child(parent);
    if (parent.status == ParentStatus::Failed || parent.status == ParentStatus::Canceled) {
      continue;
    }
    if (now_ns < parent.request.start_ns) {
      continue;
    }
    if (parent.status == ParentStatus::Pending) {
      parent.status = ParentStatus::Running;
      (void)persist(parent);
    }

    const ParentOrderRequest& request = parent.request;
    const Quantity remaining = request.quantity - parent.sent_quantity;
    if (remaining <= 0) {
      finalize(parent, now_ns);
      continue;
    }

    if (request.algo == AlgoType::Twap || request.algo == AlgoType::Vwap) {
      if (!parent.active_child_id.empty()) {
        finalize(parent, now_ns);
        continue;
      }
      while (parent.next_slice < parent.slice_quantities.size() &&
             parent.slice_quantities[parent.next_slice] <= 0) {
        ++parent.next_slice;
      }
      if (parent.next_slice >= parent.slice_quantities.size() ||
          now_ns < parent.slice_times[parent.next_slice] || !passive_price(request)) {
        finalize(parent, now_ns);
        continue;
      }
      Quantity quantity = std::min(parent.slice_quantities[parent.next_slice], remaining);
      if (quantity <= 0) {
        ++parent.next_slice;
        finalize(parent, now_ns);
        continue;
      }
      const Result sent = send_child(parent, quantity, now_ns);
      EmsResult event;
      event.result = sent;
      event.parent_id = parent_id;
      if (sent.ok()) {
        event.child_order_id = parent.active_child_id;
        ++parent.next_slice;
        (void)persist(parent);
      } else {
        parent.status = ParentStatus::Failed;
        parent.stop_reason = sent.detail;
      }
      results.push_back(std::move(event));
      finalize(parent, now_ns);
      continue;
    }

    if (request.algo == AlgoType::Pov) {
      if (now_ns < parent.next_due_ns) {
        finalize(parent, now_ns);
        continue;
      }
      parent.next_due_ns = now_ns + (request.slice_interval_ns > 0 ? request.slice_interval_ns : 1);
      if (!parent.active_child_id.empty()) {
        finalize(parent, now_ns);
        continue;
      }
      const WideInteger accumulated =
          static_cast<WideInteger>(parent.pov_volume) + static_cast<WideInteger>(volume_delta);
      parent.pov_volume = accumulated > static_cast<WideInteger>(
                                             std::numeric_limits<std::uint64_t>::max())
                              ? std::numeric_limits<std::uint64_t>::max()
                              : static_cast<std::uint64_t>(accumulated);
      const WideInteger target = static_cast<WideInteger>(parent.pov_volume) *
                                 request.participation_ppm / kPpmScale;
      Quantity quantity = target > static_cast<WideInteger>(remaining)
                              ? remaining
                              : static_cast<Quantity>(target);
      if (request.child_quantity > 0) {
        quantity = std::min(quantity, request.child_quantity);
      }
      if (quantity <= 0 || !passive_price(request)) {
        finalize(parent, now_ns);
        continue;
      }
      const Result sent = send_child(parent, quantity, now_ns);
      EmsResult event;
      event.result = sent;
      event.parent_id = parent_id;
      if (sent.ok()) {
        event.child_order_id = parent.active_child_id;
        const WideInteger consumed =
            static_cast<WideInteger>(quantity) * kPpmScale / request.participation_ppm;
        parent.pov_volume = consumed >= static_cast<WideInteger>(parent.pov_volume)
                                ? 0
                                : parent.pov_volume - static_cast<std::uint64_t>(consumed);
        (void)persist(parent);
      } else {
        parent.status = ParentStatus::Failed;
        parent.stop_reason = sent.detail;
      }
      results.push_back(std::move(event));
      finalize(parent, now_ns);
      continue;
    }

    if (!parent.active_child_id.empty()) {
      finalize(parent, now_ns);
      continue;
    }
    const Quantity quantity = std::min(remaining, request.child_quantity);
    if (quantity <= 0 || !passive_price(request)) {
      finalize(parent, now_ns);
      continue;
    }
    const Result sent = send_child(parent, quantity, now_ns);
    EmsResult event;
    event.result = sent;
    event.parent_id = parent_id;
    if (sent.ok()) {
      event.child_order_id = parent.active_child_id;
    } else {
      parent.status = ParentStatus::Failed;
      parent.stop_reason = sent.detail;
    }
    results.push_back(std::move(event));
    finalize(parent, now_ns);
  }
  return results;
}

void Ems::update_market(const MarketSnapshot& market) { markets_[market.instrument_id] = market; }

const ParentOrderState* Ems::find_parent(std::string_view parent_id) const {
  const auto found = parents_.find(parent_id);
  return found == parents_.end() ? nullptr : &found->second;
}

std::size_t Ems::active_parent_count() const {
  std::size_t count = 0;
  for (const auto& [parent_id, parent] : parents_) {
    (void)parent_id;
    if (parent.status == ParentStatus::Pending || parent.status == ParentStatus::Running) {
      ++count;
    }
  }
  return count;
}

Result Ems::cancel(std::string_view parent_id, TimeNs now_ns) {
  const auto found = parents_.find(parent_id);
  if (found == parents_.end()) {
    return failure(ErrorCode::UnknownOrder, "cancel references an unknown parent");
  }
  ParentOrderState& parent = found->second;
  if (parent.status == ParentStatus::Completed || parent.status == ParentStatus::Canceled ||
      parent.status == ParentStatus::Failed || parent.status == ParentStatus::Expired) {
    return failure(ErrorCode::InvalidState, "parent is already terminal");
  }
  reconcile_child(parent);
  Result result;
  if (!parent.active_child_id.empty()) {
    CancelOrderCommand command;
    command.command_id = "ems-cancel:" + parent.request.parent_id + ":" +
                         std::to_string(parent.cancel_sequence + 1);
    command.order_id = parent.active_child_id;
    command.timestamp_ns = now_ns;
    result = oms_.submit(command);
    if (result.ok()) {
      ++parent.cancel_sequence;
    }
  }
  parent.status = ParentStatus::Canceled;
  parent.stop_reason = "canceled by request";
  (void)persist(parent);
  return result;
}

}  // namespace oms
