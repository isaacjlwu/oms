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
#include <thread>

namespace {

volatile std::sig_atomic_t stop_requested = 0;
void handle_signal(int) { stop_requested = 1; }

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
        std::clog << "[live_risk] waiting for SHM " << name << std::endl;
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
  oms::live_pipeline::RiskLimits limits;
  limits.max_order_quantity = config.number<std::int32_t>("risk.max_order_quantity", 1);
  limits.max_order_notional = config.number<double>("risk.max_order_notional", 1000000.0);
  limits.max_market_age_ns =
      config.number<std::int64_t>("risk.max_market_age_ns", 5000000000LL);
  if (limits.max_order_quantity <= 0 || !std::isfinite(limits.max_order_notional) ||
      limits.max_order_notional < 0.0 || limits.max_market_age_ns < 0) {
    throw std::runtime_error("invalid risk limits");
  }

  oms::live_pipeline::OwnedShmWriter<::live::RiskDecision> risk_writer(
      ::live::kRiskQueue, ::live::kOrderCapacity);
  auto intent_reader = attach_reader<::live::OrderIntent>(::live::kIntentQueue);
  if (intent_reader == nullptr) return 0;
  std::clog << "[live_risk] ready max_order_quantity=" << limits.max_order_quantity
            << " max_order_notional=" << limits.max_order_notional
            << " max_market_age_ns=" << limits.max_market_age_ns << std::endl;

  std::uint64_t decisions = 0;
  std::int64_t last_status_ns = ::live::monotonic_now_ns();
  while (stop_requested == 0) {
    ::live::OrderIntent intent{};
    if (!intent_reader->try_pop(intent)) {
      intent_reader->spin_wait();
      continue;
    }
    const std::int64_t read_ns = ::live::monotonic_now_ns();
    const std::int64_t published_ns = ::live::monotonic_now_ns();
    const ::live::RiskDecision decision =
        oms::live_pipeline::evaluate_risk(intent, read_ns, published_ns, limits);
    if (!risk_writer.try_push(decision)) {
      throw std::runtime_error("risk SHM queue is full");
    }
    ++decisions;
    if (published_ns - last_status_ns >= 5000000000LL) {
      std::clog << "[live_risk] status decisions=" << decisions << std::endl;
      last_status_ns = published_ns;
    }
  }
  std::clog << "[live_risk] stopped" << std::endl;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: live_risk <config.ini>" << std::endl;
    return 2;
  }
  try {
    return run(argv[1]);
  } catch (const std::exception& error) {
    std::cerr << "[live_risk] fatal: " << error.what() << std::endl;
    return 1;
  }
}
