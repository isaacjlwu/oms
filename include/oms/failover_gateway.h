#pragma once

#include "oms/gateway.h"

#include <cstdint>
#include <functional>
#include <string>

namespace oms {

// Routes every gateway call to one active venue and switches to the standby
// after a failed connect, send, or complete-order query. The first send/query
// failure is retried once on the standby; callers still own reconciliation
// because failover cannot prove that a rejected request never reached a venue.
class FailoverGateway final : public TradeGateway {
 public:
  FailoverGateway(TradeGateway& primary, TradeGateway& secondary);

  bool connect() override;
  void disconnect() override;
  bool connected() const override;
  bool send_new(const NewOrderIntent& intent) override;
  bool send_cancel(const CancelOrderIntent& intent) override;
  OpenOrderQueryResult query_open_orders() override;
  void set_report_handler(ReportHandler handler) override;

  bool using_primary() const { return active_primary_; }
  std::uint64_t failover_count() const { return failover_count_; }
  void set_failover_handler(std::function<void(bool using_primary, const std::string& reason)> handler);

 private:
  TradeGateway& active();
  const TradeGateway& active() const;
  void switch_gateway(const std::string& reason);
  bool reconnect();

  TradeGateway& primary_;
  TradeGateway& secondary_;
  bool active_primary_{true};
  std::uint64_t failover_count_{0};
  ReportHandler handler_;
  std::function<void(bool, const std::string&)> failover_handler_;
};

}  // namespace oms
