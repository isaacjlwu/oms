#include "market/live/config.h"
#include "oms/live_pipeline.h"
#include "oms/live_shm.h"
#include "oms/openctp_gateway.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

volatile std::sig_atomic_t stop_requested = 0;
void handle_signal(int) { stop_requested = 1; }

struct StampedReport {
  oms::ExecutionReport report;
  std::int64_t callback_mono_ns{0};
};

class MonotonicReportQueue {
 public:
  explicit MonotonicReportQueue(std::size_t capacity)
      : capacity_(capacity), reports_(capacity) {}

  bool push(const oms::ExecutionReport& report) {
    const std::int64_t callback_mono_ns = ::live::monotonic_now_ns();
    std::lock_guard<std::mutex> lock(mutex_);
    if (monotonic_timestamps_.size() >= capacity_ || !reports_.push(report)) return false;
    monotonic_timestamps_.push_back(callback_mono_ns);
    return true;
  }

  template <typename Handler>
  std::size_t drain(const Handler& handler, std::size_t maximum = 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    return reports_.drain(
        [&](const oms::ExecutionReport& report) {
          if (monotonic_timestamps_.empty()) {
            throw std::runtime_error("SDK report timestamp queue is inconsistent");
          }
          const std::int64_t callback_mono_ns = monotonic_timestamps_.front();
          monotonic_timestamps_.pop_front();
          handler(StampedReport{report, callback_mono_ns});
        },
        maximum);
  }

 private:
  std::size_t capacity_;
  oms::BoundedReportQueue reports_;
  std::mutex mutex_;
  std::deque<std::int64_t> monotonic_timestamps_;
};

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
        std::clog << "[live_order_manager] waiting for SHM " << name << std::endl;
        announced = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  return nullptr;
}

oms::OpenCtpConfig load_gateway_config(const ::live::Config& values,
                                       const std::filesystem::path& config_path) {
  oms::OpenCtpConfig config;
  config.front_address = values.get("trader.front_address");
  config.broker_id = values.get("trader.broker_id");
  config.user_id = values.get("trader.user_id");
  config.password = values.get("trader.password");
  config.app_id = values.get("trader.app_id", "");
  config.auth_code = values.get("trader.auth_code", "");
  config.exchange_id = values.get("trader.exchange_id");
  config.instrument_id = values.get("trader.instrument_id");
  config.price_tick = values.number<oms::Price>("trader.price_tick", 1);
  config.timeout_ms = values.number<int>("trader.timeout_ms", 20000);
  config.price_type = oms::OpenCtpPriceType::Limit;
  const std::filesystem::path configured_flow = values.get("trader.flow_path");
  const std::filesystem::path base = config_path.has_parent_path()
                                         ? config_path.parent_path()
                                         : std::filesystem::current_path();
  config.flow_path =
      std::filesystem::absolute(configured_flow.is_relative() ? base / configured_flow
                                                              : configured_flow)
          .string();
  if (config.price_tick <= 0 || config.timeout_ms <= 0) {
    throw std::runtime_error("trader.price_tick and trader.timeout_ms must be positive");
  }
  return config;
}

class OrderManager {
 public:
  OrderManager(oms::OpenCtpGateway& gateway, const oms::OpenCtpConfig& config,
               ::live::ShmReader<::live::RiskDecision>& risk_reader,
               oms::live_pipeline::OwnedShmWriter<::live::OrderEvent>& event_writer,
               MonotonicReportQueue& reports, const std::atomic<bool>& report_failure)
      : gateway_(gateway),
        config_(config),
        risk_reader_(risk_reader),
        event_writer_(event_writer),
        reports_(reports),
        report_failure_(report_failure) {}

  void publish_position_snapshots(const oms::BrokerSnapshot& snapshot) {
    std::map<std::string, std::int64_t, std::less<>> positions;
    for (const oms::Instrument& instrument : snapshot.instruments) {
      positions.try_emplace(instrument.id, 0);
    }
    for (const auto& [instrument, position] : snapshot.account.positions) {
      positions[instrument] = position.net_quantity();
    }
    if (!positions.contains(config_.instrument_id)) {
      positions[config_.instrument_id] = 0;
    }
    for (const auto& [instrument, position] : positions) {
      if (instrument.empty()) throw std::runtime_error("snapshot contains an empty instrument");
      ::live::OrderEvent event{};
      event.type = ::live::OrderEventType::PositionSnapshot;
      event.callback_mono_ns = ::live::monotonic_now_ns();
      event.position = position;
      oms::live_pipeline::copy_text(event.instrument, instrument);
      enqueue(event);
    }
    flush_events();
    std::clog << "[live_order_manager] position snapshots=" << positions.size() << std::endl;
  }

  void run() {
    std::int64_t last_status_ns = ::live::monotonic_now_ns();
    while (stop_requested == 0) {
      const std::size_t drained = drain_reports();
      flush_events();

      bool worked = drained != 0;
      if (pending_events_.empty()) {
        ::live::RiskDecision decision{};
        if (risk_reader_.try_pop(decision)) {
          worked = true;
          process_decision(decision);
          flush_events();
        }
      }

      if (report_failure_.load(std::memory_order_acquire)) {
        throw std::runtime_error("SDK report queue overflow or callback failure");
      }
      if (gateway_disconnected_ || !gateway_.connected()) {
        throw std::runtime_error("OpenCTP trader disconnected: " + gateway_.last_error());
      }

      const std::int64_t now = ::live::monotonic_now_ns();
      if (now - last_status_ns >= 5000000000LL) {
        std::clog << "[live_order_manager] status connected=true risk_decisions=" << risk_decisions_
                  << " submitted=" << submitted_ << " sdk_reports=" << sdk_reports_
                  << " events_published=" << events_published_
                  << " pending_events=" << pending_events_.size() << std::endl;
        last_status_ns = now;
      }
      if (!worked) risk_reader_.spin_wait();
    }
    if (!pending_events_.empty()) {
      std::cerr << "[live_order_manager] stopping with " << pending_events_.size()
                << " unpublished order events" << std::endl;
    }
    std::clog << "[live_order_manager] stopped" << std::endl;
  }

 private:
  struct TrackedDecision {
    ::live::RiskDecision decision;
    std::int64_t send_enter_mono_ns{0};
    std::int64_t send_return_mono_ns{0};
  };

  void enqueue(const ::live::OrderEvent& event) {
    constexpr std::size_t kMaximumPendingEvents = ::live::kOrderCapacity * 4;
    if (pending_events_.size() >= kMaximumPendingEvents) {
      throw std::runtime_error("too many order events are pending behind a full SHM queue");
    }
    pending_events_.push_back(event);
  }

  void flush_events() {
    while (!pending_events_.empty()) {
      if (event_writer_.try_push(pending_events_.front())) {
        pending_events_.pop_front();
        ++events_published_;
        event_queue_full_since_ns_ = 0;
        continue;
      }
      const std::int64_t now = ::live::monotonic_now_ns();
      if (event_queue_full_since_ns_ == 0) {
        event_queue_full_since_ns_ = now;
        std::cerr << "[live_order_manager] order event SHM queue is full; waiting while draining "
                     "SDK reports"
                  << std::endl;
      } else if (now - event_queue_full_since_ns_ > 5000000000LL) {
        throw std::runtime_error("order event SHM queue remained full for more than five seconds");
      }
      return;
    }
  }

  std::size_t drain_reports() {
    return reports_.drain([this](const StampedReport& stamped) { on_report(stamped); });
  }

  void on_report(const StampedReport& stamped) {
    ++sdk_reports_;
    const oms::ExecutionReport& report = stamped.report;
    if (report.type == oms::ReportType::SessionConnected) {
      std::clog << "[live_order_manager] OpenCTP session connected" << std::endl;
      return;
    }
    if (report.type == oms::ReportType::SessionDisconnected) {
      gateway_disconnected_ = true;
      std::cerr << "[live_order_manager] OpenCTP session disconnected" << std::endl;
      return;
    }
    if (report.type == oms::ReportType::ReconcileRequired) {
      throw std::runtime_error("OpenCTP requires order reconciliation: " + report.text);
    }

    const auto tracked = tracked_.find(report.order_id);
    if (tracked == tracked_.end()) {
      std::clog << "[live_order_manager] ignoring report for untracked order_id=" << report.order_id
                << std::endl;
      return;
    }
    if (!report.report_id.empty() && !seen_report_ids_.insert(report.report_id).second) return;

    const oms::BrokerBinding binding = gateway_.order_binding(report.order_id).value_or(oms::BrokerBinding{});
    const auto event = oms::live_pipeline::make_execution_event(
        report, tracked->second.decision, binding, stamped.callback_mono_ns,
        tracked->second.send_enter_mono_ns, tracked->second.send_return_mono_ns);
    if (event) {
      enqueue(*event);
    }
  }

  void process_decision(const ::live::RiskDecision& decision) {
    ++risk_decisions_;
    if (decision.approved != 1) {
      enqueue(oms::live_pipeline::make_risk_rejection_event(decision, ::live::monotonic_now_ns()));
      std::clog << "[live_order_manager] risk rejected order_id=" << decision.intent.order_id
                << " reason=" << oms::live_pipeline::fixed_string(decision.reason) << std::endl;
      return;
    }

    const std::string order_id = std::to_string(decision.intent.order_id);
    if (tracked_.contains(order_id)) {
      const std::int64_t now = ::live::monotonic_now_ns();
      enqueue(oms::live_pipeline::make_submission_event(
          decision, {}, ::live::OrderEventType::SendFailed, now, now, "duplicate order_id"));
      return;
    }

    std::string conversion_error;
    auto intent = oms::live_pipeline::make_new_order_intent(
        decision, config_.price_tick, config_.instrument_id, config_.exchange_id, config_.user_id,
        conversion_error);
    if (!intent) {
      const std::int64_t now = ::live::monotonic_now_ns();
      enqueue(oms::live_pipeline::make_submission_event(
          decision, {}, ::live::OrderEventType::SendFailed, now, now, conversion_error));
      std::cerr << "[live_order_manager] conversion failed order_id=" << order_id << " error="
                << conversion_error << std::endl;
      return;
    }

    auto [tracked, inserted] = tracked_.emplace(order_id, TrackedDecision{decision, 0, 0});
    if (!inserted) throw std::runtime_error("failed to track order decision");
    tracked->second.send_enter_mono_ns = ::live::monotonic_now_ns();
    bool sent = false;
    std::string send_error;
    try {
      sent = gateway_.send_new(*intent);
    } catch (const std::exception& error) {
      send_error = error.what();
    }
    tracked->second.send_return_mono_ns = ::live::monotonic_now_ns();
    if (!sent && send_error.empty()) {
      send_error = gateway_.last_error();
      if (send_error.empty()) send_error = "OpenCTP send_new returned false";
    }
    const oms::BrokerBinding binding = gateway_.order_binding(order_id).value_or(oms::BrokerBinding{});
    const auto type = sent ? ::live::OrderEventType::Submitted : ::live::OrderEventType::SendFailed;
    enqueue(oms::live_pipeline::make_submission_event(
        decision, binding, type, tracked->second.send_enter_mono_ns,
        tracked->second.send_return_mono_ns, send_error));
    if (sent) {
      ++submitted_;
    } else {
      std::cerr << "[live_order_manager] send failed order_id=" << order_id
                << " error=" << send_error << std::endl;
    }
  }

  oms::OpenCtpGateway& gateway_;
  const oms::OpenCtpConfig& config_;
  ::live::ShmReader<::live::RiskDecision>& risk_reader_;
  oms::live_pipeline::OwnedShmWriter<::live::OrderEvent>& event_writer_;
  MonotonicReportQueue& reports_;
  const std::atomic<bool>& report_failure_;
  std::map<std::string, TrackedDecision, std::less<>> tracked_;
  std::set<std::string, std::less<>> seen_report_ids_;
  std::deque<::live::OrderEvent> pending_events_;
  std::int64_t event_queue_full_since_ns_{0};
  std::uint64_t risk_decisions_{0};
  std::uint64_t submitted_{0};
  std::uint64_t sdk_reports_{0};
  std::uint64_t events_published_{0};
  bool gateway_disconnected_{false};
};

int run(const std::string& config_path) {
  if (std::signal(SIGINT, handle_signal) == SIG_ERR ||
      std::signal(SIGTERM, handle_signal) == SIG_ERR) {
    throw std::runtime_error("cannot install signal handlers");
  }
  const ::live::Config values(config_path);
  const oms::OpenCtpConfig config = load_gateway_config(values, config_path);

  oms::live_pipeline::OwnedShmWriter<::live::OrderEvent> event_writer(
      ::live::kOrderEventQueue, ::live::kOrderCapacity);
  auto risk_reader = attach_reader<::live::RiskDecision>(::live::kRiskQueue);
  if (risk_reader == nullptr) return 0;

  MonotonicReportQueue reports(::live::kOrderCapacity * 4);
  std::atomic<bool> report_failure{false};
  oms::OpenCtpGateway gateway(config);
  gateway.set_report_handler([&reports, &report_failure](const oms::ExecutionReport& report) {
    try {
      if (!reports.push(report)) report_failure.store(true, std::memory_order_release);
    } catch (...) {
      report_failure.store(true, std::memory_order_release);
    }
  });
  if (!gateway.connect()) {
    throw std::runtime_error("OpenCTP trader connect failed: " + gateway.last_error());
  }
  std::clog << "[live_order_manager] connected front=" << config.front_address
            << " broker=" << config.broker_id << " user=" << config.user_id
            << " instrument=" << config.instrument_id << " exchange=" << config.exchange_id
            << std::endl;
  const oms::BrokerSnapshot snapshot = gateway.query_snapshot();
  if (!snapshot.complete() || !snapshot.error.empty()) {
    throw std::runtime_error("complete OpenCTP position snapshot is required: " + snapshot.error);
  }

  OrderManager manager(gateway, config, *risk_reader, event_writer, reports, report_failure);
  manager.publish_position_snapshots(snapshot);
  manager.run();
  gateway.set_report_handler({});
  gateway.disconnect();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: live_order_manager <config.ini>" << std::endl;
    return 2;
  }
  try {
    return run(argv[1]);
  } catch (const std::exception& error) {
    std::cerr << "[live_order_manager] fatal: " << error.what() << std::endl;
    return 1;
  }
}
