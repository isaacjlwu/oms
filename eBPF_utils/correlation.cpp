#include "correlation.h"

#include <algorithm>
#include <bit>
#include <deque>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace correlate {
namespace {

constexpr std::size_t kMaxPendingTicks = 8192;
constexpr std::size_t kMaxPendingOrders = 4096;
constexpr std::int64_t kPendingTimeoutNs = 30'000'000'000LL;

template <std::size_t N>
std::string field_string(const char (&value)[N]) {
  std::size_t length = 0;
  while (length < N && value[length] != '\0') ++length;
  return std::string(value, length);
}

bool same_double(double left, double right) {
  return std::bit_cast<std::uint64_t>(left) == std::bit_cast<std::uint64_t>(right);
}

bool same_features(const live::NormalizedTick& business, const ctpwire::DepthMarketData& wire) {
  return field_string(business.instrument) == wire.instrument &&
         same_double(business.last_price, wire.last_price) &&
         same_double(business.bid_price, wire.bid_price) &&
         same_double(business.ask_price, wire.ask_price);
}

std::int64_t difference(std::int64_t later, std::int64_t earlier) {
  if (later < earlier) return -1;
  const auto result = static_cast<std::uint64_t>(later) - static_cast<std::uint64_t>(earlier);
  if (result > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return -1;
  return static_cast<std::int64_t>(result);
}

struct WireTick {
  ctpwire::DepthMarketData value;
  std::uint64_t instrument_sequence{0};
  std::int64_t rx_mono_ns{0};
};

struct TickState {
  live::NormalizedTick value{};
  bool has_network{false};
  std::int64_t rx_mono_ns{0};
  bool expired{false};
};

struct WireOrder {
  std::int64_t tx_mono_ns{0};
  std::optional<std::int64_t> kernel_send_mono_ns;
};

struct ContentCandidate {
  std::int64_t mono_ns{0};
  std::string text;
};

struct OrderState {
  std::uint64_t order_id{0};
  std::uint64_t tick_id{0};
  std::optional<live::OrderIntent> intent;
  std::optional<live::RiskDecision> risk;
  std::optional<live::OrderEvent> submitted;
  std::optional<std::int64_t> tx_mono_ns;
  std::optional<std::int64_t> kernel_send_mono_ns;
  std::int64_t created_mono_ns{0};
  bool completed{false};
  bool failed{false};
};

}  // namespace

struct Correlator::Impl {
  explicit Impl(stats::Window& output) : window(output) {
    counters["unmatched"] = 0;
    counters["alignment_mismatch"] = 0;
    counters["completed"] = 0;
    counters["network_ticks"] = 0;
    counters["business_ticks"] = 0;
    counters["network_orders"] = 0;
    counters["submitted_events"] = 0;
    counters["content_tick_matches"] = 0;
    counters["content_tick_unmatched"] = 0;
    counters["content_order_matches"] = 0;
    counters["content_order_candidates"] = 0;
  }

  void count(const std::string& name, std::uint64_t amount = 1) {
    counters[name] += amount;
  }

  void align_sequence(const live::NormalizedTick& tick, std::uint64_t wire_sequence) {
    if (tick.instrument_sequence != wire_sequence) count("alignment_mismatch");
  }

  void orders_for_tick(std::uint64_t tick_id) {
    for (auto& [id, order] : orders) {
      if (order.tick_id == tick_id) try_complete(order);
    }
  }

  void match_network_tick(TickState& tick, const WireTick& wire) {
    tick.has_network = true;
    tick.rx_mono_ns = wire.rx_mono_ns;
    tick.expired = false;
    align_sequence(tick.value, wire.instrument_sequence);
    count("network_tick_matched");
    orders_for_tick(tick.value.tick_id);
  }

  void on_network_tick(const ctpwire::DepthMarketData& value, std::int64_t rx_mono_ns) {
    count("network_ticks");
    const std::uint64_t sequence = ++network_sequences[value.instrument];
    for (const std::uint64_t tick_id : business_tick_order) {
      auto found = ticks.find(tick_id);
      if (found != ticks.end() && !found->second.has_network && !found->second.expired &&
          same_features(found->second.value, value)) {
        match_network_tick(found->second, WireTick{value, sequence, rx_mono_ns});
        return;
      }
    }
    auto& pending = wire_ticks[value.instrument];
    if (pending.size() == kMaxPendingTicks) {
      pending.pop_front();
      count("unmatched");
    }
    pending.push_back(WireTick{value, sequence, rx_mono_ns});
  }

  void on_md_content(std::int64_t rx_mono_ns, std::string_view text) {
    if (text.size() < 4 || text.size() > 81) return;
    if (std::any_of(md_content.begin(), md_content.end(), [&](const auto& candidate) {
          return candidate.mono_ns == rx_mono_ns && candidate.text == text;
        }))
      return;
    if (md_content.size() == kMaxPendingTicks) md_content.pop_front();
    md_content.push_back(ContentCandidate{rx_mono_ns, std::string(text)});
  }

  void on_td_content(std::int64_t tx_mono_ns, std::string_view text) {
    auto observe = [&](std::string_view value) {
      if (value.empty() || value.size() > 1400) return;
      std::size_t digits = 0;
      bool has_order_ref_sized_digits = false;
      for (const char c : value) {
        digits = c >= '0' && c <= '9' ? digits + 1 : 0;
        if (digits == 12) {
          has_order_ref_sized_digits = true;
          break;
        }
      }
      if (!has_order_ref_sized_digits) return;
      count("content_order_candidates");
      for (const auto& [ref, order_id] : ref_to_order) {
        if (value.find(ref) != std::string_view::npos) {
          count("content_order_matches");
          on_network_order(ctpwire::InputOrder{ref, 0}, tx_mono_ns);
          return;
        }
      }
      if (std::any_of(td_content.begin(), td_content.end(), [&](const auto& candidate) {
            return candidate.mono_ns == tx_mono_ns && candidate.text == value;
          }))
        return;
      if (td_content.size() == kMaxPendingOrders) td_content.pop_front();
      td_content.push_back(ContentCandidate{tx_mono_ns, std::string(value)});
    };
    observe(text);
    const auto* data = reinterpret_cast<const std::uint8_t*>(text.data());
    ctpwire::Bytes decoded;
    if (ctpwire::decode_null_run(ctpwire::View(data, text.size()), decoded, 0) &&
        (decoded.size() != text.size() ||
         !std::equal(decoded.begin(), decoded.end(), text.begin()))) {
      observe(std::string_view(reinterpret_cast<const char*>(decoded.data()), decoded.size()));
    }
  }

  void on_tick(const live::NormalizedTick& tick) {
    count("business_ticks");
    if (tick.tick_id == 0 || tick.tick_id <= last_tick_id) count("alignment_mismatch");
    last_tick_id = std::max(last_tick_id, tick.tick_id);
    const std::string instrument = field_string(tick.instrument);
    auto [found, inserted] = ticks.try_emplace(tick.tick_id);
    if (!inserted) {
      count("alignment_mismatch");
      return;
    }
    found->second.value = tick;
    auto& pending = wire_ticks[field_string(tick.instrument)];
    auto match = std::find_if(pending.begin(), pending.end(), [&](const WireTick& wire) {
      return same_features(tick, wire.value);
    });
    if (match != pending.end()) {
      const WireTick wire = std::move(*match);
      pending.erase(match);
      match_network_tick(found->second, wire);
      return;
    }
    auto content = md_content.end();
    for (auto candidate = md_content.begin(); candidate != md_content.end(); ++candidate) {
      if (candidate->text == instrument && candidate->mono_ns <= tick.callback_mono_ns)
        content = candidate;
    }
    if (content != md_content.end()) {
      ctpwire::DepthMarketData wire;
      wire.instrument = instrument;
      wire.last_price = tick.last_price;
      wire.bid_price = tick.bid_price;
      wire.ask_price = tick.ask_price;
      wire.volume = static_cast<std::int32_t>(tick.volume);
      const std::int64_t rx = content->mono_ns;
      md_content.erase(content);
      count("content_tick_matches");
      count("network_ticks");
      match_network_tick(found->second,
                         WireTick{wire, ++network_sequences[instrument], rx});
      return;
    }
    count("content_tick_unmatched");
    business_tick_order.push_back(tick.tick_id);
    if (business_tick_order.size() > kMaxPendingTicks) {
      const std::uint64_t expired = business_tick_order.front();
      business_tick_order.pop_front();
      auto state = ticks.find(expired);
      if (state != ticks.end() && !state->second.has_network) {
        state->second.expired = true;
        count("unmatched");
      }
    }
  }

  OrderState& order_for(std::uint64_t order_id, std::uint64_t tick_id,
                        std::int64_t created_ns) {
    auto [found, inserted] = orders.try_emplace(order_id);
    if (inserted) {
      found->second.order_id = order_id;
      found->second.tick_id = tick_id;
      found->second.created_mono_ns = created_ns;
    } else if (found->second.tick_id != 0 && tick_id != 0 &&
               found->second.tick_id != tick_id && !found->second.failed) {
      found->second.failed = true;
      count("alignment_mismatch");
      count("unmatched");
    }
    if (found->second.created_mono_ns == 0) found->second.created_mono_ns = created_ns;
    return found->second;
  }

  void on_intent(const live::OrderIntent& intent) {
    auto& order = order_for(intent.order_id, intent.tick_id, intent.strategy_read_mono_ns);
    order.intent = intent;
    try_complete(order);
  }

  void on_risk(const live::RiskDecision& risk) {
    auto& order = order_for(risk.intent.order_id, risk.intent.tick_id,
                            risk.risk_read_mono_ns);
    if (!order.intent) order.intent = risk.intent;
    order.risk = risk;
    try_complete(order);
  }

  bool assign_wire(OrderState& order, std::int64_t tx_mono_ns,
                   std::optional<std::int64_t> kernel_send_mono_ns) {
    if (!order.submitted || order.completed || order.failed) return false;
    const std::int64_t enter = order.submitted->send_enter_mono_ns;
    if (enter > 0 && tx_mono_ns < enter) {
      if (!order.failed) count("unmatched");
      order.failed = true;
      return false;
    }
    order.tx_mono_ns = tx_mono_ns;
    order.kernel_send_mono_ns = kernel_send_mono_ns;
    try_complete(order);
    return true;
  }

  void on_network_order(const ctpwire::InputOrder& wire, std::int64_t tx_mono_ns,
                        std::optional<std::int64_t> kernel_send_mono_ns = std::nullopt) {
    count("network_orders");
    if (kernel_send_mono_ns) count("kernel_send_matched");
    const auto mapped = ref_to_order.find(wire.order_ref);
    if (mapped != ref_to_order.end()) {
      auto order = orders.find(mapped->second);
      if (order != orders.end() &&
          assign_wire(order->second, tx_mono_ns, kernel_send_mono_ns))
        return;
    }
    auto& pending = pending_wire_orders[wire.order_ref];
    if (pending.size() == kMaxPendingOrders) {
      pending.pop_front();
      count("unmatched");
    }
    pending.push_back(WireOrder{tx_mono_ns, kernel_send_mono_ns});
  }

  void on_order_event(const live::OrderEvent& event) {
    if (event.type != live::OrderEventType::Submitted) return;
    count("submitted_events");
    auto& order = order_for(event.order_id, event.tick_id, event.send_enter_mono_ns);
    order.submitted = event;
    const std::string ref = field_string(event.order_ref);
    if (ref.empty()) {
      order.failed = true;
      count("unmatched");
      return;
    }
    const auto previous = ref_to_order.find(ref);
    if (previous != ref_to_order.end() && previous->second != event.order_id) {
      count("alignment_mismatch");
    }
    ref_to_order[ref] = event.order_id;
    auto content = std::find_if(td_content.begin(), td_content.end(), [&](const auto& candidate) {
      return candidate.text.find(ref) != std::string::npos &&
             (event.send_enter_mono_ns <= 0 || candidate.mono_ns >= event.send_enter_mono_ns);
    });
    if (content != td_content.end()) {
      const std::int64_t tx = content->mono_ns;
      td_content.erase(content);
      count("content_order_matches");
      on_network_order(ctpwire::InputOrder{ref, 0}, tx);
    }
    auto pending = pending_wire_orders.find(ref);
    if (pending != pending_wire_orders.end()) {
      auto& candidates = pending->second;
      auto match = std::find_if(candidates.begin(), candidates.end(), [&](const WireOrder& wire) {
        return event.send_enter_mono_ns <= 0 || wire.tx_mono_ns >= event.send_enter_mono_ns;
      });
      if (match != candidates.end()) {
        const std::int64_t tx = match->tx_mono_ns;
        const auto kernel_send = match->kernel_send_mono_ns;
        candidates.erase(match);
        assign_wire(order, tx, kernel_send);
      }
      if (candidates.empty()) pending_wire_orders.erase(pending);
    }
    try_complete(order);
  }

  void try_complete(OrderState& order) {
    if (order.completed || order.failed || !order.intent || !order.risk || !order.submitted ||
        !order.tx_mono_ns)
      return;
    const auto tick = ticks.find(order.tick_id);
    if (tick == ticks.end() || !tick->second.has_network) return;
    const auto& intent = *order.intent;
    const auto& risk = *order.risk;
    const auto& submitted = *order.submitted;
    const auto& market = tick->second.value;
    if (intent.tick_id != order.tick_id || risk.intent.tick_id != order.tick_id ||
        submitted.tick_id != order.tick_id || intent.order_id != order.order_id ||
        risk.intent.order_id != order.order_id || submitted.order_id != order.order_id) {
      order.failed = true;
      count("alignment_mismatch");
      count("unmatched");
      return;
    }
    if (!window.add(stats::Metric::T2O,
                    difference(*order.tx_mono_ns, tick->second.rx_mono_ns))) {
      order.failed = true;
      count("unmatched");
      return;
    }
    window.add(stats::Metric::NetworkRxToMdCallback,
               difference(market.callback_mono_ns, tick->second.rx_mono_ns));
    window.add(stats::Metric::MdCallbackToPublished,
               difference(market.published_mono_ns, market.callback_mono_ns));
    window.add(stats::Metric::StrategyReadToPublished,
               difference(intent.strategy_published_mono_ns, intent.strategy_read_mono_ns));
    window.add(stats::Metric::RiskReadToPublished,
               difference(risk.risk_published_mono_ns, risk.risk_read_mono_ns));
    window.add(stats::Metric::SendEnterToReturn,
               difference(submitted.send_return_mono_ns, submitted.send_enter_mono_ns));
    window.add(stats::Metric::MarketPublishedToStrategyRead,
               difference(intent.strategy_read_mono_ns, intent.market_published_mono_ns));
    window.add(stats::Metric::StrategyPublishedToRiskRead,
               difference(risk.risk_read_mono_ns, intent.strategy_published_mono_ns));
    window.add(stats::Metric::RiskPublishedToSendEnter,
               difference(submitted.send_enter_mono_ns, risk.risk_published_mono_ns));
    window.add(stats::Metric::SendEnterToNetworkTx,
               difference(*order.tx_mono_ns, submitted.send_enter_mono_ns));
    window.add_diagnostic(
        stats::Diagnostic::SendReturnToNetworkTx,
        *order.tx_mono_ns - submitted.send_return_mono_ns);
    if (order.kernel_send_mono_ns) {
      window.add(stats::Metric::SendEnterToKernelSend,
                 difference(*order.kernel_send_mono_ns, submitted.send_enter_mono_ns));
      window.add(stats::Metric::KernelSendToNetworkTx,
                 difference(*order.tx_mono_ns, *order.kernel_send_mono_ns));
      window.add_diagnostic(
          stats::Diagnostic::SendReturnToKernelSend,
          *order.kernel_send_mono_ns - submitted.send_return_mono_ns);
    }
    order.completed = true;
    count("completed");
  }

  void poll(std::int64_t now) {
    for (auto& [instrument, pending] : wire_ticks) {
      while (!pending.empty() && now >= pending.front().rx_mono_ns &&
             now - pending.front().rx_mono_ns > kPendingTimeoutNs) {
        pending.pop_front();
        count("unmatched");
      }
    }
    while (!business_tick_order.empty()) {
      const auto found = ticks.find(business_tick_order.front());
      if (found == ticks.end() || found->second.has_network || found->second.expired) {
        business_tick_order.pop_front();
        continue;
      }
      const std::int64_t published = found->second.value.published_mono_ns;
      if (published <= 0 || now < published || now - published <= kPendingTimeoutNs) break;
      found->second.expired = true;
      business_tick_order.pop_front();
      count("unmatched");
    }
    for (auto& [ref, pending] : pending_wire_orders) {
      while (!pending.empty() && now >= pending.front().tx_mono_ns &&
             now - pending.front().tx_mono_ns > kPendingTimeoutNs) {
        pending.pop_front();
        count("unmatched");
      }
    }
    for (auto& [id, order] : orders) {
      if (!order.completed && !order.failed && order.created_mono_ns > 0 &&
          now >= order.created_mono_ns && now - order.created_mono_ns > kPendingTimeoutNs) {
        order.failed = true;
        count("unmatched");
      }
    }
  }

  stats::Window& window;
  std::unordered_map<std::string, std::uint64_t> network_sequences;
  std::unordered_map<std::string, std::deque<WireTick>> wire_ticks;
  std::unordered_map<std::uint64_t, TickState> ticks;
  std::deque<std::uint64_t> business_tick_order;
  std::uint64_t last_tick_id{0};
  std::unordered_map<std::uint64_t, OrderState> orders;
  std::unordered_map<std::string, std::uint64_t> ref_to_order;
  std::unordered_map<std::string, std::deque<WireOrder>> pending_wire_orders;
  std::deque<ContentCandidate> md_content;
  std::deque<ContentCandidate> td_content;
  std::map<std::string, std::uint64_t, std::less<>> counters;
};

Correlator::Correlator(stats::Window& window) : impl_(new Impl(window)) {}
Correlator::~Correlator() = default;
void Correlator::on_network_tick(const ctpwire::DepthMarketData& tick, std::int64_t rx) {
  impl_->on_network_tick(tick, rx);
}
void Correlator::on_network_order(const ctpwire::InputOrder& order, std::int64_t tx,
                                  std::optional<std::int64_t> kernel_send) {
  impl_->on_network_order(order, tx, kernel_send);
}
void Correlator::on_md_content(std::int64_t rx, std::string_view text) {
  impl_->on_md_content(rx, text);
}
void Correlator::on_td_content(std::int64_t tx, std::string_view text) {
  impl_->on_td_content(tx, text);
}
void Correlator::on_tick(const live::NormalizedTick& tick) { impl_->on_tick(tick); }
void Correlator::on_intent(const live::OrderIntent& intent) { impl_->on_intent(intent); }
void Correlator::on_risk(const live::RiskDecision& risk) { impl_->on_risk(risk); }
void Correlator::on_order_event(const live::OrderEvent& event) { impl_->on_order_event(event); }
void Correlator::poll(std::int64_t now) { impl_->poll(now); }
const std::map<std::string, std::uint64_t, std::less<>>& Correlator::counters() const {
  return impl_->counters;
}

}  // namespace correlate
