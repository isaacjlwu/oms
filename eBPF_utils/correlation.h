#pragma once

#include "ctp_protocol.h"
#include "latency_stats.h"
#include "market/live/protocol.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace correlate {

class Correlator {
 public:
  explicit Correlator(stats::Window& window);
  ~Correlator();
  Correlator(const Correlator&) = delete;
  Correlator& operator=(const Correlator&) = delete;

  void on_network_tick(const ctpwire::DepthMarketData& tick, std::int64_t rx_mono_ns);
  void on_network_order(const ctpwire::InputOrder& order, std::int64_t tx_mono_ns,
                        std::optional<std::int64_t> kernel_send_mono_ns = std::nullopt);
  void on_md_content(std::int64_t rx_mono_ns, std::string_view exact_leaf);
  void on_td_content(std::int64_t tx_mono_ns, std::string_view exact_leaf);
  void on_tick(const live::NormalizedTick& tick);
  void on_intent(const live::OrderIntent& intent);
  void on_risk(const live::RiskDecision& risk);
  void on_order_event(const live::OrderEvent& event);
  void poll(std::int64_t now_mono_ns);

  const std::map<std::string, std::uint64_t, std::less<>>& counters() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace correlate
