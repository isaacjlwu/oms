#include "oms/failover_gateway.h"

#include <utility>

namespace oms {

FailoverGateway::FailoverGateway(TradeGateway& primary, TradeGateway& secondary)
    : primary_(primary), secondary_(secondary) {
  const auto forward = [this](const ExecutionReport& report) {
    if (handler_) {
      handler_(report);
    }
  };
  primary_.set_report_handler(forward);
  secondary_.set_report_handler(forward);
}

TradeGateway& FailoverGateway::active() { return active_primary_ ? primary_ : secondary_; }

const TradeGateway& FailoverGateway::active() const {
  return active_primary_ ? primary_ : secondary_;
}

bool FailoverGateway::connect() {
  if (active().connect()) {
    return true;
  }
  switch_gateway("active gateway connect failed");
  return active().connect();
}

void FailoverGateway::disconnect() {
  primary_.disconnect();
  secondary_.disconnect();
}

bool FailoverGateway::connected() const { return active().connected(); }

bool FailoverGateway::send_new(const NewOrderIntent& intent) {
  if (!connected() && !connect()) {
    return false;
  }
  if (active().send_new(intent)) {
    return true;
  }
  switch_gateway("send_new failed");
  if (!reconnect()) {
    return false;
  }
  return active().send_new(intent);
}

bool FailoverGateway::send_cancel(const CancelOrderIntent& intent) {
  if (!connected() && !connect()) {
    return false;
  }
  if (active().send_cancel(intent)) {
    return true;
  }
  switch_gateway("send_cancel failed");
  if (!reconnect()) {
    return false;
  }
  return active().send_cancel(intent);
}

OpenOrderQueryResult FailoverGateway::query_open_orders() {
  OpenOrderQueryResult result = active().query_open_orders();
  if (result.status == QueryStatus::Complete) {
    return result;
  }
  const std::string error = result.error;
  switch_gateway("open-order query is incomplete");
  if (!reconnect()) {
    result.error = "primary and standby are unavailable: " + error;
    return result;
  }
  result = active().query_open_orders();
  if (result.status != QueryStatus::Complete) {
    result.error = error + "; standby: " + result.error;
  }
  return result;
}

void FailoverGateway::set_report_handler(ReportHandler handler) {
  handler_ = std::move(handler);
  const auto forward = [this](const ExecutionReport& report) {
    if (handler_) {
      handler_(report);
    }
  };
  primary_.set_report_handler(forward);
  secondary_.set_report_handler(forward);
}

void FailoverGateway::set_failover_handler(
    std::function<void(bool using_primary, const std::string& reason)> handler) {
  failover_handler_ = std::move(handler);
}

bool FailoverGateway::reconnect() {
  if (active().connected()) {
    return true;
  }
  return active().connect();
}

void FailoverGateway::switch_gateway(const std::string& reason) {
  active().disconnect();
  active_primary_ = !active_primary_;
  ++failover_count_;
  if (failover_handler_) {
    failover_handler_(active_primary_, reason);
  }
}

}  // namespace oms
