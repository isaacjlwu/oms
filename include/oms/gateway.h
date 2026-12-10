#pragma once

#include "oms/domain.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace oms {

struct OpenOrderQueryResult {
  QueryStatus status{QueryStatus::Failed};
  std::vector<BrokerOrder> orders;
  std::string error;
  bool complete() const { return status == QueryStatus::Complete; }
  bool empty() const { return orders.empty(); }
};

class TradeGateway {
 public:
  using ReportHandler = std::function<void(const ExecutionReport&)>;

  virtual ~TradeGateway() = default;
  virtual bool connect() = 0;
  virtual void disconnect() = 0;
  virtual bool connected() const = 0;
  virtual bool send_new(const NewOrderIntent& intent) = 0;
  virtual bool send_cancel(const CancelOrderIntent& intent) = 0;
  virtual bool on_market(const MarketSnapshot& /*market*/) { return true; }
  virtual OpenOrderQueryResult query_open_orders() = 0;
  virtual void set_report_handler(ReportHandler handler) = 0;
};

class SimulatedGateway final : public TradeGateway {
 public:
  explicit SimulatedGateway(std::uint64_t seed = 1);
  ~SimulatedGateway() override;

  bool connect() override;
  void disconnect() override;
  bool connected() const override { return connected_; }
  bool send_new(const NewOrderIntent& intent) override;
  bool send_cancel(const CancelOrderIntent& intent) override;
  OpenOrderQueryResult query_open_orders() override;
  void set_report_handler(ReportHandler handler) override { handler_ = std::move(handler); }

  void set_auto_accept(bool enabled) { auto_accept_ = enabled; }
  void set_auto_cancel(bool enabled) { auto_cancel_ = enabled; }
  void set_drop_reports(bool enabled) { drop_reports_ = enabled; }
  void set_duplicate_reports(bool enabled) { duplicate_reports_ = enabled; }
  void set_query_status(QueryStatus status) { query_status_ = status; }
  void emit(const ExecutionReport& report);
  void schedule(ExecutionReport report, TimeNs deliver_at_ns);
  void advance(TimeNs now_ns);
  std::size_t external_new_count() const { return external_new_count_; }
  std::size_t external_cancel_count() const { return external_cancel_count_; }
  std::uint64_t seed() const { return seed_; }

 private:
  struct Scheduled {
    TimeNs deliver_at_ns;
    std::uint64_t ordinal;
    ExecutionReport report;
  };

  void deliver(const ExecutionReport& report);

  std::uint64_t seed_;
  ReportHandler handler_;
  bool connected_{false};
  bool auto_accept_{true};
  bool auto_cancel_{true};
  bool drop_reports_{false};
  bool duplicate_reports_{false};
  QueryStatus query_status_{QueryStatus::Complete};
  std::size_t external_new_count_{0};
  std::size_t external_cancel_count_{0};
  std::unordered_map<std::string, BrokerOrder> open_orders_;
  std::map<std::string, CancelOrderIntent, std::less<>> open_cancels_;
  std::vector<Scheduled> scheduled_;
  std::uint64_t next_ordinal_{0};
  std::uint64_t next_report_id_{0};
};

class BoundedReportQueue {
 public:
  explicit BoundedReportQueue(std::size_t capacity) : capacity_(capacity) {}
  bool push(const ExecutionReport& report);
  std::size_t drain(const TradeGateway::ReportHandler& handler, std::size_t maximum = 0);
  std::size_t size() const;

 private:
  std::size_t capacity_;
  mutable std::mutex mutex_;
  std::deque<ExecutionReport> reports_;
};

class BoundedMarketQueue {
 public:
  using Handler = std::function<void(const MarketSnapshot&)>;
  explicit BoundedMarketQueue(std::size_t capacity) : capacity_(capacity) {}
  bool push(const MarketSnapshot& market);
  std::size_t drain(const Handler& handler, std::size_t maximum = 0);
  std::size_t size() const;

 private:
  std::size_t capacity_;
  mutable std::mutex mutex_;
  std::deque<MarketSnapshot> markets_;
};

}  // namespace oms
