#pragma once

#include "market/live/protocol.h"
#include "oms/domain.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace oms::live_pipeline {

enum class LiveStrategyMode : std::uint8_t { Target = 1, Aggressive = 2, Grid = 3 };
enum class LiveOrderDirection : std::uint8_t { Buy = 1, Sell = 2, Alternate = 3 };

struct LiveStrategyConfig {
  LiveStrategyMode mode{LiveStrategyMode::Target};
  LiveOrderDirection direction{LiveOrderDirection::Buy};
  std::int64_t target_position{0};
  std::int32_t order_quantity{1};
  std::uint64_t max_orders{1};
  std::int32_t price_offset_ticks{0};
  Price price_tick{1};
  std::int32_t grid_step_ticks{10};
  double grid_anchor_price{0.0};
};

class LiveStrategy {
 public:
  explicit LiveStrategy(LiveStrategyConfig config) : config_(config) {}

  void on_event(const ::live::OrderEvent& event);
  std::optional<::live::OrderIntent> on_tick(const ::live::NormalizedTick& tick,
                                             std::int64_t strategy_read_mono_ns,
                                             std::int64_t strategy_published_mono_ns);
  void commit(const ::live::OrderIntent& intent);

 private:
  struct OrderState {
    ::live::Side side{::live::Side::Buy};
    std::int64_t reported_cumulative{0};
  };
  struct ContractState {
    std::int64_t position{0};
    bool has_snapshot{false};
    double grid_anchor{0.0};
    std::map<std::uint64_t, OrderState> orders;
  };

  LiveStrategyConfig config_;
  std::uint64_t generated_orders_{0};
  std::uint64_t next_order_id_{1};
  std::map<std::string, ContractState, std::less<>> states_;
};

struct RiskLimits {
  std::int32_t max_order_quantity{1};
  double max_order_notional{1000000.0};
  std::int64_t max_market_age_ns{5000000000LL};
};

enum class RiskReasonCode : std::uint8_t {
  None = 0,
  InvalidQuantity = 1,
  QuantityLimit = 2,
  InvalidPrice = 3,
  NotionalLimit = 4,
  PriceBand = 5,
  StaleMarket = 6,
};

::live::RiskDecision evaluate_risk(const ::live::OrderIntent& intent,
                                   std::int64_t risk_read_mono_ns,
                                   std::int64_t risk_published_mono_ns,
                                   const RiskLimits& limits);

bool price_from_double(double price, Price tick, Price& converted) noexcept;

std::optional<NewOrderIntent> make_new_order_intent(const ::live::RiskDecision& decision,
                                                    Price price_tick,
                                                    std::string_view expected_instrument,
                                                    std::string_view expected_exchange,
                                                    std::string_view account_id,
                                                    std::string& error);

::live::OrderEvent make_submission_event(const ::live::RiskDecision& decision,
                                         const BrokerBinding& binding,
                                         ::live::OrderEventType type,
                                         std::int64_t send_enter_mono_ns,
                                         std::int64_t send_return_mono_ns,
                                         std::string_view text = {});

::live::OrderEvent make_risk_rejection_event(const ::live::RiskDecision& decision,
                                             std::int64_t callback_mono_ns);

std::optional<::live::OrderEvent> make_execution_event(const ExecutionReport& report,
                                                       const ::live::RiskDecision& decision,
                                                       const BrokerBinding& binding,
                                                       std::int64_t callback_mono_ns,
                                                       std::int64_t send_enter_mono_ns,
                                                       std::int64_t send_return_mono_ns);

template <std::size_t N>
std::string fixed_string(const char (&value)[N]) {
  std::size_t size = 0;
  while (size < N && value[size] != '\0') ++size;
  return std::string(value, size);
}

template <std::size_t N>
void copy_text(char (&destination)[N], std::string_view value) {
  static_assert(N > 0);
  const std::size_t count = value.size() < N - 1 ? value.size() : N - 1;
  if (count != 0) std::memcpy(destination, value.data(), count);
  destination[count] = '\0';
}

}  // namespace oms::live_pipeline
