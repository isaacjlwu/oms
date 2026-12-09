#include "oms/fix_gateway.h"
#include "oms/oms.h"

#include "Application.h"
#include "Dictionary.h"
#include "FixValues.h"
#include "MessageStore.h"
#include "Session.h"
#include "SessionSettings.h"
#include "SocketAcceptor.h"
#include "Utility.h"
#include "fix44/ExecutionReport.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef FIX44_XML_PATH
#define FIX44_XML_PATH "spec/FIX44.xml"
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Latencies = std::vector<std::int64_t>;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class BenchmarkAcceptor final : public FIX::Application {
 public:
  void onCreate(const FIX::SessionID&) override {}

  void onLogon(const FIX::SessionID&) override {
    logons_.fetch_add(1, std::memory_order_relaxed);
  }

  void onLogout(const FIX::SessionID&) override {}
  void toAdmin(FIX::Message&, const FIX::SessionID&) override {}
  void toApp(FIX::Message&, const FIX::SessionID&) override EXCEPT(FIX::DoNotSend) {}

  void fromAdmin(const FIX::Message&, const FIX::SessionID&) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue,
             FIX::RejectLogon) {}

  void fromApp(const FIX::Message& message, const FIX::SessionID& session_id) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue,
             FIX::UnsupportedMessageType) {
    try {
      if (message.getHeader().getField(FIX::FIELD::MsgType) != "D") {
        return;
      }

      FIX::ClOrdID cl_ord_id;
      FIX::Side side;
      message.getField(cl_ord_id);
      message.getField(side);
      const auto& order_id = cl_ord_id.getValue();
      const auto& quantity = message.getField(FIX::FIELD::OrderQty);

      bool inserted = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        inserted = external_order_ids_.insert(order_id).second;
      }
      if (!inserted) {
        duplicate_external_orders_.fetch_add(1, std::memory_order_relaxed);
      }

      FIX44::ExecutionReport report(
          FIX::OrderID("benchmark-broker-" + order_id),
          FIX::ExecID("benchmark-exec-" + order_id), FIX::ExecType(FIX::ExecType_NEW),
          FIX::OrdStatus(FIX::OrdStatus_NEW), side, FIX::LeavesQty(0.0),
          FIX::CumQty(0.0), FIX::AvgPx(0.0));
      report.set(cl_ord_id);
      report.setField(FIX::FIELD::LeavesQty, quantity);
      if (!FIX::Session::sendToTarget(report, session_id)) {
        errors_.fetch_add(1, std::memory_order_relaxed);
      }
    } catch (...) {
      errors_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::size_t logons() const { return logons_.load(std::memory_order_relaxed); }
  std::size_t errors() const { return errors_.load(std::memory_order_relaxed); }
  std::size_t duplicate_external_orders() const {
    return duplicate_external_orders_.load(std::memory_order_relaxed);
  }
  std::size_t external_order_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return external_order_ids_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::set<std::string, std::less<>> external_order_ids_;
  std::atomic<std::size_t> logons_{0};
  std::atomic<std::size_t> errors_{0};
  std::atomic<std::size_t> duplicate_external_orders_{0};
};

FIX::SessionSettings acceptor_settings(std::uint16_t port,
                                       const std::string& dictionary_path) {
  FIX::Dictionary defaults;
  defaults.setString(FIX::CONNECTION_TYPE, "acceptor");
  defaults.setInt(FIX::SOCKET_ACCEPT_PORT, static_cast<int>(port));
  defaults.setBool(FIX::SOCKET_REUSE_ADDRESS, true);
  defaults.setString(FIX::ALLOWED_REMOTE_ADDRESSES, "127.0.0.1");
  defaults.setInt(FIX::HEARTBTINT, 1);
  defaults.setInt(FIX::RECONNECT_INTERVAL, 1);
  defaults.setInt(FIX::LOGON_TIMEOUT, 2);
  defaults.setInt(FIX::LOGOUT_TIMEOUT, 2);
  defaults.setBool(FIX::NON_STOP_SESSION, true);
  defaults.setBool(FIX::USE_DATA_DICTIONARY, true);
  defaults.setString(FIX::DATA_DICTIONARY, dictionary_path);
  defaults.setBool(FIX::CHECK_LATENCY, false);
  defaults.setBool(FIX::RESET_ON_LOGON, false);
  defaults.setBool(FIX::RESET_ON_LOGOUT, false);
  defaults.setBool(FIX::RESET_ON_DISCONNECT, false);
  defaults.setBool(FIX::PERSIST_MESSAGES, true);

  const FIX::SessionID session_id(FIX::BeginString_FIX44, "SERVER", "CLIENT");
  FIX::Dictionary session;
  session.setString(FIX::BEGINSTRING, FIX::BeginString_FIX44);
  session.setString(FIX::SENDERCOMPID, "SERVER");
  session.setString(FIX::TARGETCOMPID, "CLIENT");
  FIX::SessionSettings settings;
  settings.set(defaults);
  settings.set(session_id, session);
  return settings;
}

template <typename Engine>
struct StopGuard {
  ~StopGuard() {
    if (engine != nullptr && !engine->isStopped()) {
      engine->stop(true);
    }
  }
  Engine* engine{nullptr};
};

bool wait_for_logon(const oms::QuickFixGateway& gateway,
                    const BenchmarkAcceptor& acceptor) {
  const auto deadline = Clock::now() + std::chrono::seconds(10);
  while (Clock::now() < deadline) {
    if (gateway.connected() && acceptor.logons() >= 1) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return gateway.connected() && acceptor.logons() >= 1;
}

std::int64_t wait_for_acceptance(oms::Oms& order_manager,
                                 const std::string& order_id,
                                 Clock::time_point started) {
  const auto timeout = std::chrono::seconds(10);
  for (;;) {
    order_manager.drain_reports();
    const auto* order = order_manager.find_order(order_id);
    require(order != nullptr, "order missing after submission: " + order_id);
    if (order->status == oms::OrderStatus::Accepted) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started)
          .count();
    }
    require(order->status == oms::OrderStatus::PendingNew,
            "order did not reach Accepted: " + order_id);
    require(Clock::now() - started < timeout,
            "timed out waiting for execution report: " + order_id);
    std::this_thread::yield();
  }
}

std::int64_t percentile(const Latencies& sorted, std::size_t numerator,
                        std::size_t denominator) {
  require(!sorted.empty() && numerator > 0 && numerator <= denominator,
          "invalid percentile input");
  const auto count = sorted.size();
  const auto whole = count / denominator;
  const auto remainder = count % denominator;
  const auto rank = whole * numerator +
                    (remainder * numerator + denominator - 1) / denominator;
  return sorted.at(rank - 1);
}

void print_round(std::size_t round, const Latencies& sorted) {
  std::cout << "{\"round\":" << round << ",\"orders\":" << sorted.size()
            << ",\"p50_ns\":" << percentile(sorted, 50, 100)
            << ",\"p95_ns\":" << percentile(sorted, 95, 100)
            << ",\"p99_ns\":" << percentile(sorted, 99, 100)
            << ",\"p999_ns\":" << percentile(sorted, 999, 1000) << "}\n";
}

bool parse_positive(std::string_view text, std::size_t& value) {
  if (text.empty()) {
    return false;
  }
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
         value > 0;
}

void run_benchmark(std::size_t rounds, std::size_t count,
                   const std::string& dictionary_path) {
  require(rounds <= std::numeric_limits<std::size_t>::max() / count,
          "rounds multiplied by count overflows size_t");
  const auto total = rounds * count;

  const FIX::socket_handle probe = FIX::socket_createAcceptor(0, true);
  require(probe != INVALID_SOCKET_HANDLE, "unable to allocate a local FIX port");
  const auto port = static_cast<std::uint16_t>(FIX::socket_hostport(probe));
  FIX::socket_close(probe);
  require(port != 0, "unable to determine the local FIX port");

  BenchmarkAcceptor acceptor_application;
  FIX::MemoryStoreFactory acceptor_store;
  FIX::SocketAcceptor acceptor(acceptor_application, acceptor_store,
                               acceptor_settings(port, dictionary_path));
  StopGuard<FIX::SocketAcceptor> acceptor_guard{&acceptor};
  acceptor.start();

  oms::QuickFixConfig gateway_config;
  gateway_config.host = "127.0.0.1";
  gateway_config.port = port;
  gateway_config.sender_comp_id = "CLIENT";
  gateway_config.target_comp_id = "SERVER";
  gateway_config.fix44_xml_path = dictionary_path;
  oms::QuickFixGateway gateway(gateway_config);
  oms::Instrument instrument{"BENCH", 1, 1, 100, 1, 0, 0};
  oms::RiskConfig risk_config;
  risk_config.allow_overdraft = true;
  oms::RiskEngine risk({{instrument.id, instrument}}, risk_config);
  oms::Oms order_manager(std::move(risk), gateway);

  require(gateway.connect(), "QuickFIX initiator failed to start");
  require(wait_for_logon(gateway, acceptor_application),
          "QuickFIX session failed to log on");
  order_manager.drain_reports();

  Latencies all_latencies;
  all_latencies.reserve(total);
  for (std::size_t round = 0; round < rounds; ++round) {
    Latencies round_latencies;
    round_latencies.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      const auto suffix = std::to_string(round) + "-" + std::to_string(index);
      oms::NewOrderCommand command;
      command.command_id = "benchmark-command-" + suffix;
      command.order_id = "benchmark-order-" + suffix;
      command.instrument_id = instrument.id;
      command.side = oms::Side::Buy;
      command.price = 100;
      command.quantity = 1;

      const auto started = Clock::now();
      command.timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 started.time_since_epoch())
                                 .count();
      const auto result = order_manager.submit(command);
      require(result.ok() && !result.duplicate,
              "new-order submission failed for " + command.order_id + ": " +
                  result.detail);
      round_latencies.push_back(wait_for_acceptance(order_manager, command.order_id, started));
    }

    all_latencies.insert(all_latencies.end(), round_latencies.begin(), round_latencies.end());
    std::sort(round_latencies.begin(), round_latencies.end());
    print_round(round + 1, round_latencies);
  }

  order_manager.drain_reports();
  require(acceptor_application.errors() == 0, "acceptor failed to process or acknowledge orders");
  require(acceptor_application.duplicate_external_orders() == 0,
          "duplicate NewOrderSingle messages detected");
  require(acceptor_application.external_order_count() == total,
          "external order count does not match the requested count");
  require(order_manager.state().orders.size() == total,
          "OMS order count does not match the requested count");
  require(std::all_of(order_manager.state().orders.begin(),
                      order_manager.state().orders.end(),
                      [](const auto& entry) {
                        return entry.second.status == oms::OrderStatus::Accepted;
                      }),
          "one or more OMS orders are not Accepted");
  require(order_manager.state().session_connected,
          "OMS did not apply the QuickFIX session-connected event");

  std::sort(all_latencies.begin(), all_latencies.end());
  std::cout << "{\"summary\":{\"rounds\":" << rounds << ",\"orders\":" << total
            << ",\"accepted\":" << total
            << ",\"duplicate_external_orders\":"
            << acceptor_application.duplicate_external_orders()
            << ",\"p50_ns\":" << percentile(all_latencies, 50, 100) << "}}\n";

  gateway.disconnect();
  acceptor.stop(true);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 4) {
    std::cerr << "usage: fix_benchmark [rounds] [count] [FIX44.xml]\n";
    return 2;
  }

  std::size_t rounds = 5;
  std::size_t count = 500;
  std::string dictionary_path = FIX44_XML_PATH;
  if (argc > 1 && !parse_positive(argv[1], rounds)) {
    std::cerr << "rounds must be a positive integer\n";
    return 2;
  }
  if (argc > 2 && !parse_positive(argv[2], count)) {
    std::cerr << "count must be a positive integer\n";
    return 2;
  }
  if (argc > 3) {
    dictionary_path = argv[3];
  }

  try {
    run_benchmark(rounds, count, dictionary_path);
  } catch (const std::exception& error) {
    std::cerr << "fix_benchmark: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
