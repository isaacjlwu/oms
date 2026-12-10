#include "oms/gateway.h"

#include <algorithm>

namespace oms {

SimulatedGateway::SimulatedGateway(std::uint64_t seed) : seed_(seed) {
  open_orders_.reserve(1024);
}
SimulatedGateway::~SimulatedGateway() = default;

bool SimulatedGateway::connect() {
  if (connected_) {
    return true;
  }
  connected_ = true;
  ExecutionReport report;
  report.report_id = "sim-connected-" + std::to_string(++next_report_id_);
  report.type = ReportType::SessionConnected;
  deliver(report);
  return true;
}

void SimulatedGateway::disconnect() {
  if (!connected_) {
    return;
  }
  connected_ = false;
  ExecutionReport report;
  report.report_id = "sim-disconnected-" + std::to_string(++next_report_id_);
  report.type = ReportType::SessionDisconnected;
  deliver(report);
}

bool SimulatedGateway::send_new(const NewOrderIntent& intent) {
  if (!connected_ || open_orders_.contains(intent.order_id)) {
    return false;
  }
  ++external_new_count_;
  BrokerOrder order;
  order.intent = intent;
  order.leaves_quantity = intent.quantity;
  open_orders_.emplace(intent.order_id, order);
  if (auto_accept_) {
    ExecutionReport report;
    report.report_id = "sim-accepted-" + std::to_string(++next_report_id_);
    report.order_id = intent.order_id;
    report.type = ReportType::Accepted;
    report.leaves_quantity = intent.quantity;
    emit(report);
  }
  return true;
}

bool SimulatedGateway::send_cancel(const CancelOrderIntent& intent) {
  if (!connected_) {
    return false;
  }
  ++external_cancel_count_;
  open_cancels_[intent.order_id] = intent;
  if (auto_cancel_) {
    const auto order = open_orders_.find(intent.order_id);
    if (order == open_orders_.end()) {
      ExecutionReport report;
      report.report_id = "sim-cancel-rejected-" + std::to_string(++next_report_id_);
      report.order_id = intent.order_id;
      report.type = ReportType::CancelRejected;
      report.text = "unknown open order";
      emit(report);
      return true;
    }
    ExecutionReport report;
    report.report_id = "sim-canceled-" + std::to_string(++next_report_id_);
    report.order_id = intent.order_id;
    report.type = ReportType::Canceled;
    report.leaves_quantity = 0;
    emit(report);
  }
  return true;
}

OpenOrderQueryResult SimulatedGateway::query_open_orders() {
  OpenOrderQueryResult result;
  result.status = query_status_;
  if (query_status_ != QueryStatus::Complete) {
    result.error = "simulated query is not complete";
    return result;
  }
  result.orders.reserve(open_orders_.size());
  for (const auto& [order_id, order] : open_orders_) {
    (void)order_id;
    result.orders.push_back(order);
  }
  std::sort(result.orders.begin(), result.orders.end(), [](const BrokerOrder& left, const BrokerOrder& right) {
    return left.intent.order_id < right.intent.order_id;
  });
  return result;
}

void SimulatedGateway::emit(const ExecutionReport& report) {
  const auto open = open_orders_.find(report.order_id);
  if (open != open_orders_.end()) {
    open->second.cumulative_quantity = report.cumulative_quantity;
    open->second.leaves_quantity = report.leaves_quantity;
    if (report.type == ReportType::Trade) {
      open->second.status = report.leaves_quantity == 0 ? OrderStatus::Filled : OrderStatus::PartiallyFilled;
    } else if (report.type == ReportType::Canceled) {
      open->second.status = OrderStatus::Canceled;
    } else if (report.type == ReportType::Rejected) {
      open->second.status = OrderStatus::Rejected;
    } else if (report.type == ReportType::Accepted) {
      open->second.status = report.cumulative_quantity > 0 ? OrderStatus::PartiallyFilled
                                                           : OrderStatus::Accepted;
    }
  }
  deliver(report);
  if (report.type == ReportType::Canceled || report.type == ReportType::Rejected ||
      (report.type == ReportType::Trade && report.leaves_quantity == 0)) {
    open_orders_.erase(report.order_id);
    open_cancels_.erase(report.order_id);
  }
}

void SimulatedGateway::schedule(ExecutionReport report, TimeNs deliver_at_ns) {
  scheduled_.push_back(Scheduled{deliver_at_ns, next_ordinal_++, std::move(report)});
}

void SimulatedGateway::advance(TimeNs now_ns) {
  std::stable_sort(scheduled_.begin(), scheduled_.end(), [](const Scheduled& left, const Scheduled& right) {
    if (left.deliver_at_ns != right.deliver_at_ns) {
      return left.deliver_at_ns < right.deliver_at_ns;
    }
    return left.ordinal < right.ordinal;
  });
  while (!scheduled_.empty() && scheduled_.front().deliver_at_ns <= now_ns) {
    ExecutionReport report = scheduled_.front().report;
    scheduled_.erase(scheduled_.begin());
    emit(report);
  }
}

void SimulatedGateway::deliver(const ExecutionReport& report) {
  if (drop_reports_ || !handler_) {
    return;
  }
  handler_(report);
  if (duplicate_reports_) {
    handler_(report);
  }
}

bool BoundedReportQueue::push(const ExecutionReport& report) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (reports_.size() >= capacity_) {
    return false;
  }
  reports_.push_back(report);
  return true;
}

std::size_t BoundedReportQueue::drain(const TradeGateway::ReportHandler& handler,
                                      std::size_t maximum) {
  // Reuse the batch buffer across calls so draining does not allocate every time.
  thread_local std::vector<ExecutionReport> batch;
  batch.clear();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t count = maximum == 0 ? reports_.size() : std::min(maximum, reports_.size());
    batch.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      batch.push_back(std::move(reports_.front()));
      reports_.pop_front();
    }
  }
  for (const auto& report : batch) {
    handler(report);
  }
  return batch.size();
}

std::size_t BoundedReportQueue::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return reports_.size();
}

bool BoundedMarketQueue::push(const MarketSnapshot& market) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (markets_.size() >= capacity_) {
    return false;
  }
  markets_.push_back(market);
  return true;
}

std::size_t BoundedMarketQueue::drain(const Handler& handler, std::size_t maximum) {
  // Reuse the batch buffer across calls so draining does not allocate every time.
  thread_local std::vector<MarketSnapshot> batch;
  batch.clear();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t count = maximum == 0 ? markets_.size() : std::min(maximum, markets_.size());
    batch.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      batch.push_back(std::move(markets_.front()));
      markets_.pop_front();
    }
  }
  for (const auto& market : batch) {
    handler(market);
  }
  return batch.size();
}

std::size_t BoundedMarketQueue::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return markets_.size();
}

}  // namespace oms
