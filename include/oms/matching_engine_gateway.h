#pragma once

#include "oms/gateway.h"
#include "sim/full_book.h"

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace oms {

struct MatchingEngineOrderBinding {
  std::string order_id;
  sim::OrderId numeric_id{0};
  NewOrderIntent intent;
  bool operator==(const MatchingEngineOrderBinding&) const = default;
};

struct MatchingEngineGatewayState {
  sim::FullBookSnapshot book;
  std::vector<MatchingEngineOrderBinding> bindings;
  sim::OrderId next_order_id{1};
  sim::OrderId next_external_order_id{std::numeric_limits<sim::OrderId>::max()};
  std::uint64_t next_report_id{0};
  sim::TimeNs next_time_ns{1};
  bool connected{false};
};

class MatchingEngineGateway final : public TradeGateway {
 public:
  explicit MatchingEngineGateway(std::vector<Instrument> instruments);

  bool connect() override;
  void disconnect() override;
  bool connected() const override { return connected_; }
  bool send_new(const NewOrderIntent& intent) override;
  bool send_cancel(const CancelOrderIntent& intent) override;
  bool on_market(const MarketSnapshot& market) override;
  OpenOrderQueryResult query_open_orders() override;
  void set_report_handler(ReportHandler handler) override { handler_ = std::move(handler); }

  // External liquidity has no OMS order mapping. Any reports belonging to
  // previously submitted OMS orders are still delivered.
  void submit_external(const sim::NewOrder& order);
  const sim::FullBook& book() const { return book_; }
  MatchingEngineGatewayState capture_state() const;
  bool restore_state(const MatchingEngineGatewayState& state, std::string* error = nullptr);

 private:
  void handle(const std::vector<sim::Event>& events);
  void emit(const ExecutionReport& report, sim::OrderId numeric_id = 0);
  ExecutionReport base_report(const sim::Event& event, sim::OrderId numeric_id) const;
  sim::NewOrder convert(const NewOrderIntent& intent, sim::OrderId numeric_id);
  void rebuild_open_orders();

  sim::FullBook book_;
  std::map<std::string, sim::InstrumentId, std::less<>> instruments_;
  std::map<std::string, MatchingEngineOrderBinding, std::less<>> bindings_;
  std::map<sim::OrderId, std::string> order_names_;
  std::map<std::string, BrokerOrder, std::less<>> open_orders_;
  ReportHandler handler_;
  sim::OrderId next_order_id_{1};
  sim::OrderId next_external_order_id_{std::numeric_limits<sim::OrderId>::max()};
  std::uint64_t next_report_id_{0};
  sim::TimeNs next_time_ns_{1};
  bool connected_{false};
};

}  // namespace oms
