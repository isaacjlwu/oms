#include "market/live/config.h"
#include "oms/live_pipeline.h"
#include "oms/live_shm.h"

#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

volatile std::sig_atomic_t stop_requested = 0;
void handle_signal(int) { stop_requested = 1; }

oms::live_pipeline::LiveStrategyMode parse_mode(std::string_view value) {
  using oms::live_pipeline::LiveStrategyMode;
  if (value == "target") return LiveStrategyMode::Target;
  if (value == "aggressive") return LiveStrategyMode::Aggressive;
  if (value == "grid") return LiveStrategyMode::Grid;
  throw std::runtime_error("strategy.mode must be target, aggressive, or grid");
}

oms::live_pipeline::LiveOrderDirection parse_direction(std::string_view value) {
  using oms::live_pipeline::LiveOrderDirection;
  if (value == "buy") return LiveOrderDirection::Buy;
  if (value == "sell") return LiveOrderDirection::Sell;
  if (value == "alternate") return LiveOrderDirection::Alternate;
  throw std::runtime_error("strategy.direction must be buy, sell, or alternate");
}

oms::live_pipeline::LiveStrategyConfig load_strategy_config(const ::live::Config& config) {
  oms::live_pipeline::LiveStrategyConfig result;
  result.mode = parse_mode(config.get("strategy.mode", "target"));
  result.direction = parse_direction(config.get("strategy.direction", "buy"));
  result.target_position = config.number<std::int64_t>("strategy.target_position", 0);
  result.order_quantity = config.number<std::int32_t>("strategy.order_quantity", 1);
  result.max_orders = config.number<std::uint64_t>("strategy.max_orders", 1);
  result.price_offset_ticks = config.number<std::int32_t>("strategy.price_offset_ticks", 0);
  result.price_tick = config.number<oms::Price>("trader.price_tick", 1);
  result.grid_step_ticks = config.number<std::int32_t>("strategy.grid_step_ticks", 10);
  result.grid_anchor_price = config.number<double>("strategy.grid_anchor_price", 0.0);
  if (result.target_position < 0 || result.order_quantity <= 0 || result.price_tick <= 0 ||
      result.price_offset_ticks < 0 || result.grid_step_ticks <= 0 ||
      !std::isfinite(result.grid_anchor_price) || result.grid_anchor_price < 0.0) {
    throw std::runtime_error("invalid strategy configuration");
  }
  return result;
}

template <typename T>
std::unique_ptr<::live::ShmReader<T>> attach_reader(const char* name) {
  bool announced = false;
  while (stop_requested == 0) {
    try {
      return std::make_unique<::live::ShmReader<T>>(name);
    } catch (const std::exception& error) {
      const std::string message = error.what();
      if (message.find("shm_open(read)") == std::string::npos &&
          message.find("fstat") == std::string::npos) {
        throw;
      }
      if (!announced) {
        std::clog << "[live_strategy] waiting for SHM " << name << std::endl;
        announced = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  return nullptr;
}

int run(const std::string& config_path) {
  if (std::signal(SIGINT, handle_signal) == SIG_ERR ||
      std::signal(SIGTERM, handle_signal) == SIG_ERR) {
    throw std::runtime_error("cannot install signal handlers");
  }
  const ::live::Config config(config_path);
  const auto settings = load_strategy_config(config);

  oms::live_pipeline::OwnedShmWriter<::live::OrderIntent> intent_writer(
      ::live::kIntentQueue, ::live::kOrderCapacity);
  auto tick_reader = attach_reader<::live::NormalizedTick>(::live::kTickQueue);
  auto event_reader = attach_reader<::live::OrderEvent>(::live::kOrderEventQueue);
  if (tick_reader == nullptr || event_reader == nullptr) return 0;

  oms::live_pipeline::LiveStrategy strategy(settings);
  std::clog << "[live_strategy] ready mode=" << config.get("strategy.mode", "target")
            << " direction=" << config.get("strategy.direction", "buy")
            << " order_quantity=" << settings.order_quantity
            << " max_orders=" << settings.max_orders
            << " price_offset_ticks=" << settings.price_offset_ticks
            << " grid_step_ticks=" << settings.grid_step_ticks << std::endl;
  std::uint64_t ticks_read = 0;
  std::uint64_t intents_published = 0;
  std::int64_t last_status_ns = ::live::monotonic_now_ns();
  while (stop_requested == 0) {
    bool worked = false;
    ::live::OrderEvent event{};
    while (event_reader->try_pop(event)) {
      worked = true;
      strategy.on_event(event);
      if (event.type == ::live::OrderEventType::PositionSnapshot) {
        std::clog << "[live_strategy] snapshot instrument="
                  << oms::live_pipeline::fixed_string(event.instrument)
                  << " net_position=" << event.position << std::endl;
      }
    }

    ::live::NormalizedTick tick{};
    if (tick_reader->try_pop(tick)) {
      worked = true;
      const std::int64_t read_ns = ::live::monotonic_now_ns();
      ++ticks_read;
      const auto intent = strategy.on_tick(tick, read_ns, ::live::monotonic_now_ns());
      if (intent) {
        if (!intent_writer.try_push(*intent)) {
          throw std::runtime_error("intent SHM queue is full");
        }
        strategy.commit(*intent);
        ++intents_published;
      }
      if (read_ns - last_status_ns >= 5000000000LL) {
        std::clog << "[live_strategy] status ticks=" << ticks_read
                  << " intents=" << intents_published << std::endl;
        last_status_ns = read_ns;
      }
    }
    if (!worked) tick_reader->spin_wait();
  }
  std::clog << "[live_strategy] stopped" << std::endl;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: live_strategy <config.ini>" << std::endl;
    return 2;
  }
  try {
    return run(argv[1]);
  } catch (const std::exception& error) {
    std::cerr << "[live_strategy] fatal: " << error.what() << std::endl;
    return 1;
  }
}
