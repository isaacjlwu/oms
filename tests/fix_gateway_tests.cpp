#include "oms/fix_gateway.h"

#include "Application.h"
#include "FixValues.h"
#include "MessageStore.h"
#include "Session.h"
#include "SessionSettings.h"
#include "SocketAcceptor.h"
#include "Utility.h"
#include "fix44/ExecutionReport.h"
#include "fix44/OrderCancelReject.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef FIX44_XML_PATH
#define FIX44_XML_PATH "spec/FIX44.xml"
#endif

namespace {

int failures = 0;
std::uint64_t checks = 0;
std::string dictionary_path = FIX44_XML_PATH;

#define CHECK(expression)                                              \
  do {                                                                 \
    ++checks;                                                          \
    if (!(expression)) {                                               \
      ++failures;                                                      \
      std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " \
                << #expression << '\n';                                \
    }                                                                  \
  } while (false)

template <typename Predicate>
bool wait_for(Predicate predicate,
              std::chrono::milliseconds timeout = std::chrono::milliseconds(6000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

std::string optional_field(const FIX::FieldMap& fields, int tag) {
  return fields.isSetField(tag) ? fields.getField(tag) : std::string{};
}

struct WireMessage {
  std::string type;
  std::uint64_t sequence{0};
  bool incoming{false};
  bool poss_dup{false};
  bool gap_fill{false};
  std::string test_req_id;
  std::string cl_ord_id;
  std::string orig_cl_ord_id;
  std::string exec_id;
  std::string symbol;
  std::string side;
  std::string quantity;
  std::string price;
};

WireMessage wire_message(const FIX::Message& message, bool incoming) {
  WireMessage record;
  record.incoming = incoming;
  record.type = optional_field(message.getHeader(), FIX::FIELD::MsgType);
  const auto sequence = optional_field(message.getHeader(), FIX::FIELD::MsgSeqNum);
  if (!sequence.empty()) {
    record.sequence = static_cast<std::uint64_t>(std::stoull(sequence));
  }
  record.poss_dup = optional_field(message.getHeader(), FIX::FIELD::PossDupFlag) == "Y";
  record.gap_fill = optional_field(message, FIX::FIELD::GapFillFlag) == "Y";
  record.test_req_id = optional_field(message, FIX::FIELD::TestReqID);
  record.cl_ord_id = optional_field(message, FIX::FIELD::ClOrdID);
  record.orig_cl_ord_id = optional_field(message, FIX::FIELD::OrigClOrdID);
  record.exec_id = optional_field(message, FIX::FIELD::ExecID);
  record.symbol = optional_field(message, FIX::FIELD::Symbol);
  record.side = optional_field(message, FIX::FIELD::Side);
  record.quantity = optional_field(message, FIX::FIELD::OrderQty);
  record.price = optional_field(message, FIX::FIELD::Price);
  return record;
}

class ServerApplication final : public FIX::Application {
 public:
  void onCreate(const FIX::SessionID&) override {}

  void onLogon(const FIX::SessionID&) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++logons_;
  }

  void onLogout(const FIX::SessionID&) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++logouts_;
  }

  void toAdmin(FIX::Message& message, const FIX::SessionID&) override { record(message, false); }

  void toApp(FIX::Message& message, const FIX::SessionID&) override EXCEPT(FIX::DoNotSend) {
    record(message, false);
  }

  void fromAdmin(const FIX::Message& message, const FIX::SessionID&) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue,
             FIX::RejectLogon) {
    record(message, true);
  }

  void fromApp(const FIX::Message& message, const FIX::SessionID& session_id) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue,
             FIX::UnsupportedMessageType) {
    record(message, true);
    try {
      const auto type = optional_field(message.getHeader(), FIX::FIELD::MsgType);
      if (type == "D") {
        handle_new(message, session_id);
      } else if (type == "F") {
        handle_cancel(message, session_id);
      }
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++errors_;
    }
  }

  std::size_t logons() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return logons_;
  }

  std::size_t logouts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return logouts_;
  }

  std::size_t errors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return errors_;
  }

  std::size_t admin_count(const std::string& type, bool incoming) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        messages_.begin(), messages_.end(), [&](const WireMessage& message) {
          return message.type == type && message.incoming == incoming;
        }));
  }

  std::size_t gap_fill_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        messages_.begin(), messages_.end(), [](const WireMessage& message) {
          return !message.incoming && message.type == "4" && message.gap_fill;
        }));
  }

  std::size_t execution_count(const std::string& exec_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        messages_.begin(), messages_.end(), [&](const WireMessage& message) {
          return !message.incoming && message.type == "8" && message.exec_id == exec_id;
        }));
  }

  std::size_t possdup_execution_count(const std::string& exec_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        messages_.begin(), messages_.end(), [&](const WireMessage& message) {
          return !message.incoming && message.type == "8" && message.exec_id == exec_id &&
                 message.poss_dup;
        }));
  }

  std::uint64_t execution_sequence(const std::string& exec_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& message : messages_) {
      if (!message.incoming && message.type == "8" && message.exec_id == exec_id &&
          !message.poss_dup) {
        return message.sequence;
      }
    }
    return 0;
  }

  std::uint64_t last_admin_sequence(const std::string& type, bool incoming) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto found = messages_.rbegin(); found != messages_.rend(); ++found) {
      if (found->type == type && found->incoming == incoming) {
        return found->sequence;
      }
    }
    return 0;
  }

  bool heartbeat_with_test_id(const std::string& test_req_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(messages_.begin(), messages_.end(), [&](const WireMessage& message) {
      return message.incoming && message.type == "0" && message.test_req_id == test_req_id;
    });
  }

  WireMessage incoming_order(const std::string& type, const std::string& cl_ord_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& message : messages_) {
      if (message.incoming && message.type == type && message.cl_ord_id == cl_ord_id) {
        return message;
      }
    }
    return {};
  }

 private:
  void record(const FIX::Message& message, bool incoming) {
    auto record = wire_message(message, incoming);
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.push_back(std::move(record));
  }

  bool send(FIX::Message& message, const FIX::SessionID& session_id) {
    try {
      return FIX::Session::sendToTarget(message, session_id);
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++errors_;
      return false;
    }
  }

  void send_execution(const FIX::SessionID& session_id, const std::string& cl_ord_id,
                      const std::string& orig_cl_ord_id, const std::string& exec_id,
                      char exec_type, char ord_status, std::int64_t cumulative,
                      std::int64_t leaves, std::int64_t last_quantity,
                      std::int64_t last_price) {
    FIX44::ExecutionReport report(FIX::OrderID("broker-" + cl_ord_id), FIX::ExecID(exec_id),
                                  FIX::ExecType(exec_type), FIX::OrdStatus(ord_status),
                                  FIX::Side(FIX::Side_BUY), FIX::LeavesQty(0.0),
                                  FIX::CumQty(0.0), FIX::AvgPx(0.0));
    report.set(FIX::ClOrdID(cl_ord_id));
    if (!orig_cl_ord_id.empty()) {
      report.set(FIX::OrigClOrdID(orig_cl_ord_id));
    }
    report.setField(FIX::FIELD::CumQty, std::to_string(cumulative));
    report.setField(FIX::FIELD::LeavesQty, std::to_string(leaves));
    report.setField(FIX::FIELD::LastQty, std::to_string(last_quantity));
    report.setField(FIX::FIELD::LastPx, std::to_string(last_price));
    if (!send(report, session_id)) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++errors_;
    }
  }

  void handle_new(const FIX::Message& message, const FIX::SessionID& session_id) {
    const auto order_id = optional_field(message, FIX::FIELD::ClOrdID);
    if (order_id == "order-gap") {
      auto* session = FIX::Session::lookupSession(session_id);
      if (session == nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++errors_;
        return;
      }
      const auto next = session->getExpectedSenderNum();
      session->setNextSenderMsgSeqNum(next + std::uint64_t{1});
    }

    if (order_id == "order-bad") {
      send_execution(session_id, order_id, "", "exec-bad", FIX::ExecType_NEW,
                     FIX::OrdStatus_NEW, -1, 1, 0, 99);
      return;
    }
    if (order_id == "order-3") {
      send_execution(session_id, order_id, "", "exec-collision", FIX::ExecType_TRADE,
                     FIX::OrdStatus_PARTIALLY_FILLED, 1, 9, 1, 103);
      send_execution(session_id, order_id, "", "exec-collision", FIX::ExecType_TRADE,
                     FIX::OrdStatus_PARTIALLY_FILLED, 2, 8, 1, 103);
      return;
    }

    const auto quantity =
        static_cast<std::int64_t>(std::stoll(optional_field(message, FIX::FIELD::OrderQty)));
    const auto price =
        static_cast<std::int64_t>(std::stoll(optional_field(message, FIX::FIELD::Price)));
    send_execution(session_id, order_id, "", "exec-open-" + order_id, FIX::ExecType_NEW,
                   FIX::OrdStatus_NEW, 0, quantity, 0, price);
    if (order_id == "order-1") {
      send_execution(session_id, order_id, "", "exec-trade-1", FIX::ExecType_TRADE,
                     FIX::OrdStatus_PARTIALLY_FILLED, 4, 6, 4, price);
    }
  }

  void handle_cancel(const FIX::Message& message, const FIX::SessionID& session_id) {
    const auto command_id = optional_field(message, FIX::FIELD::ClOrdID);
    const auto order_id = optional_field(message, FIX::FIELD::OrigClOrdID);
    if (order_id == "order-2") {
      FIX44::OrderCancelReject reject(FIX::OrderID("broker-" + order_id), FIX::ClOrdID(command_id),
                                      FIX::OrigClOrdID(order_id), FIX::OrdStatus(FIX::OrdStatus_NEW),
                                      FIX::CxlRejResponseTo(FIX::CxlRejResponseTo_ORDER_CANCEL_REQUEST));
      reject.set(FIX::CxlRejReason(1));
      reject.set(FIX::Text("cancel rejected"));
      if (!send(reject, session_id)) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++errors_;
      }
      return;
    }
    send_execution(session_id, command_id, order_id, "exec-" + command_id,
                   FIX::ExecType_CANCELED, FIX::OrdStatus_CANCELED, 4, 0, 0, 101);
  }

  mutable std::mutex mutex_;
  std::vector<WireMessage> messages_;
  std::size_t logons_{0};
  std::size_t logouts_{0};
  std::size_t errors_{0};
};

class ReportCapture {
 public:
  void add(const oms::ExecutionReport& report) {
    std::lock_guard<std::mutex> lock(mutex_);
    reports_.push_back(report);
  }

  std::size_t count(oms::ReportType type) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        reports_.begin(), reports_.end(),
        [&](const oms::ExecutionReport& report) { return report.type == type; }));
  }

  std::size_t count_order(oms::ReportType type, const std::string& order_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        reports_.begin(), reports_.end(), [&](const oms::ExecutionReport& report) {
          return report.type == type && report.order_id == order_id;
        }));
  }

  std::size_t count_report_id(const std::string& report_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        reports_.begin(), reports_.end(), [&](const oms::ExecutionReport& report) {
          return report.report_id == report_id;
        }));
  }

  std::vector<oms::ExecutionReport> snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reports_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<oms::ExecutionReport> reports_;
};

const oms::ExecutionReport* find_report(const std::vector<oms::ExecutionReport>& reports,
                                        oms::ReportType type, const std::string& order_id) {
  const auto found = std::find_if(reports.begin(), reports.end(), [&](const oms::ExecutionReport& report) {
    return report.type == type && report.order_id == order_id;
  });
  return found == reports.end() ? nullptr : &*found;
}

FIX::SessionSettings acceptor_settings(std::uint16_t port) {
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

bool send_resend_request(const FIX::SessionID& client_id, std::uint64_t sequence) {
  FIX::Message request;
  request.getHeader().setField(FIX::MsgType(FIX::MsgType_ResendRequest));
  request.setField(FIX::FIELD::BeginSeqNo, std::to_string(sequence));
  request.setField(FIX::FIELD::EndSeqNo, std::to_string(sequence));
  try {
    return FIX::Session::sendToTarget(request, client_id);
  } catch (...) {
    return false;
  }
}

void run_gateway_test() {
  const FIX::socket_handle probe = FIX::socket_createAcceptor(0, true);
  CHECK(probe != INVALID_SOCKET_HANDLE);
  if (probe == INVALID_SOCKET_HANDLE) {
    return;
  }
  const auto port = static_cast<std::uint16_t>(FIX::socket_hostport(probe));
  FIX::socket_close(probe);
  CHECK(port != 0);

  const FIX::SessionID server_id(FIX::BeginString_FIX44, "SERVER", "CLIENT");
  const FIX::SessionID client_id(FIX::BeginString_FIX44, "CLIENT", "SERVER");
  ServerApplication server;
  FIX::MemoryStoreFactory server_store;
  FIX::SocketAcceptor acceptor(server, server_store, acceptor_settings(port));
  StopGuard<FIX::SocketAcceptor> acceptor_guard{&acceptor};
  acceptor.start();

  oms::QuickFixConfig config;
  config.host = "127.0.0.1";
  config.port = port;
  config.sender_comp_id = "CLIENT";
  config.target_comp_id = "SERVER";
  config.fix44_xml_path = dictionary_path;
  oms::QuickFixGateway gateway(config);
  ReportCapture capture;
  gateway.set_report_handler([&](const oms::ExecutionReport& report) { capture.add(report); });

  CHECK(gateway.query_open_orders().empty());
  CHECK(gateway.connect());
  const auto initial_logon = wait_for([&] {
    return gateway.connected() && server.logons() == 1 &&
           capture.count(oms::ReportType::SessionConnected) == 1;
  });
  CHECK(initial_logon);
  if (!initial_logon) {
    return;
  }
  CHECK(gateway.connected());
  CHECK(capture.count(oms::ReportType::SessionConnected) == 1);

  oms::NewOrderIntent first;
  first.command_id = "command-1";
  first.order_id = "order-1";
  first.instrument_id = "TEST";
  first.side = oms::Side::Buy;
  first.price = 101;
  first.quantity = 10;
  CHECK(gateway.send_new(first));
  CHECK(wait_for([&] { return capture.count_order(oms::ReportType::Trade, "order-1") == 1; }));

  auto reports = capture.snapshot();
  const auto* accepted = find_report(reports, oms::ReportType::Accepted, "order-1");
  CHECK(accepted != nullptr);
  if (accepted != nullptr) {
    CHECK(accepted->report_id == "exec-open-order-1");
    CHECK(accepted->cumulative_quantity == 0);
    CHECK(accepted->leaves_quantity == 10);
    CHECK(!accepted->poss_dup);
  }
  const auto* trade = find_report(reports, oms::ReportType::Trade, "order-1");
  CHECK(trade != nullptr);
  if (trade != nullptr) {
    CHECK(trade->report_id == "exec-trade-1");
    CHECK(trade->cumulative_quantity == 4);
    CHECK(trade->leaves_quantity == 6);
    CHECK(trade->last_quantity == 4);
    CHECK(trade->last_price == 101);
  }
  const auto new_wire = server.incoming_order("D", "order-1");
  CHECK(new_wire.cl_ord_id == "order-1");
  CHECK(new_wire.symbol == "TEST");
  CHECK(new_wire.side == "1");
  CHECK(new_wire.quantity == "10");
  CHECK(new_wire.price == "101");

  const auto trade_sequence = server.execution_sequence("exec-trade-1");
  CHECK(trade_sequence != 0);
  if (trade_sequence == 0) {
    return;
  }
  auto* recovering_client = FIX::Session::lookupSession(client_id);
  CHECK(recovering_client != nullptr);
  if (recovering_client == nullptr) {
    return;
  }
  recovering_client->setNextTargetMsgSeqNum(trade_sequence);
  CHECK(send_resend_request(client_id, trade_sequence));
  CHECK(wait_for([&] {
    return server.execution_count("exec-trade-1") >= 2 &&
           server.possdup_execution_count("exec-trade-1") >= 1 &&
           capture.count_report_id("exec-trade-1") >= 2;
  }));
  recovering_client->setNextTargetMsgSeqNum(trade_sequence + 1);
  reports = capture.snapshot();
  const auto* original_trade = find_report(reports, oms::ReportType::Trade, "order-1");
  const auto duplicate_trade = std::find_if(reports.begin(), reports.end(), [](const oms::ExecutionReport& report) {
    return report.report_id == "exec-trade-1" && report.poss_dup;
  });
  CHECK(duplicate_trade != reports.end());
  CHECK(original_trade != nullptr);
  if (original_trade != nullptr && duplicate_trade != reports.end()) {
    CHECK(duplicate_trade->timestamp_ns == original_trade->timestamp_ns);
  }
  CHECK(server.execution_count("exec-trade-1") == 2);
  CHECK(server.possdup_execution_count("exec-trade-1") == 1);

  oms::CancelOrderIntent cancel;
  cancel.command_id = "cancel-1";
  cancel.order_id = "order-1";
  CHECK(gateway.send_cancel(cancel));
  CHECK(wait_for([&] { return capture.count_order(oms::ReportType::Canceled, "order-1") == 1; }));
  reports = capture.snapshot();
  const auto* canceled = find_report(reports, oms::ReportType::Canceled, "order-1");
  CHECK(canceled != nullptr);
  if (canceled != nullptr) {
    CHECK(canceled->report_id == "exec-cancel-1");
    CHECK(canceled->cumulative_quantity == 4);
    CHECK(canceled->leaves_quantity == 0);
  }
  const auto cancel_wire = server.incoming_order("F", "cancel-1");
  CHECK(cancel_wire.cl_ord_id == "cancel-1");
  CHECK(cancel_wire.orig_cl_ord_id == "order-1");
  CHECK(cancel_wire.symbol == "TEST");

  oms::NewOrderIntent second = first;
  second.command_id = "command-2";
  second.order_id = "order-2";
  second.quantity = 5;
  CHECK(gateway.send_new(second));
  cancel.command_id = "cancel-2";
  cancel.order_id = "order-2";
  CHECK(gateway.send_cancel(cancel));
  CHECK(wait_for([&] { return capture.count_order(oms::ReportType::CancelRejected, "order-2") == 1; }));
  reports = capture.snapshot();
  const auto* cancel_rejected = find_report(reports, oms::ReportType::CancelRejected, "order-2");
  CHECK(cancel_rejected != nullptr);
  if (cancel_rejected != nullptr) {
    CHECK(!cancel_rejected->report_id.empty());
    CHECK(cancel_rejected->text == "cancel rejected");
  }

  oms::NewOrderIntent collision = first;
  collision.command_id = "command-3";
  collision.order_id = "order-3";
  collision.price = 103;
  CHECK(gateway.send_new(collision));
  CHECK(wait_for([&] { return capture.count_order(oms::ReportType::Trade, "order-3") == 2; }));
  reports = capture.snapshot();
  std::vector<std::string> collision_ids;
  for (const auto& report : reports) {
    if (report.type == oms::ReportType::Trade && report.order_id == "order-3") {
      collision_ids.push_back(report.report_id);
    }
  }
  CHECK(collision_ids.size() == 2);
  if (collision_ids.size() == 2) {
    CHECK(collision_ids[0] == "exec-collision");
    CHECK(collision_ids[1] == collision_ids[0]);
  }

  oms::NewOrderIntent invalid = first;
  invalid.command_id = "command-bad";
  invalid.order_id = "order-bad";
  invalid.quantity = 1;
  invalid.price = 99;
  CHECK(gateway.send_new(invalid));
  CHECK(wait_for([&] { return capture.count_order(oms::ReportType::Rejected, "order-bad") == 1; }));
  reports = capture.snapshot();
  const auto* invalid_report = find_report(reports, oms::ReportType::Rejected, "order-bad");
  CHECK(invalid_report != nullptr);
  if (invalid_report != nullptr) {
    CHECK(invalid_report->text.find("InvalidReport:") == 0);
    CHECK(!invalid_report->report_id.empty());
  }

  oms::NewOrderIntent gap = first;
  gap.command_id = "command-gap";
  gap.order_id = "order-gap";
  gap.quantity = 3;
  gap.price = 105;
  CHECK(gateway.send_new(gap));
  CHECK(wait_for([&] { return server.admin_count("2", true) >= 1 && server.gap_fill_count() >= 1; }));
  CHECK(wait_for([&] { return server.execution_count("exec-open-order-gap") >= 1; }));

  FIX::Message test_request;
  test_request.getHeader().setField(FIX::MsgType(FIX::MsgType_TestRequest));
  test_request.setField(FIX::TestReqID("gateway-heartbeat"));
  CHECK(FIX::Session::sendToTarget(test_request, server_id));
  CHECK(wait_for([&] { return server.heartbeat_with_test_id("gateway-heartbeat"); }));

  const auto logons_before = server.logons();
  const auto logon_sequence_before = server.last_admin_sequence("A", true);
  auto* server_session = FIX::Session::lookupSession(server_id);
  CHECK(server_session != nullptr);
  if (server_session == nullptr) {
    return;
  }
  server_session->disconnect();
  CHECK(wait_for([&] { return capture.count(oms::ReportType::SessionDisconnected) >= 1; }));
  CHECK(wait_for([&] {
    return gateway.connected() && server.logons() > logons_before &&
           capture.count(oms::ReportType::SessionConnected) >= 2;
  }));
  CHECK(server.last_admin_sequence("A", true) > logon_sequence_before);
  CHECK(capture.count(oms::ReportType::SessionDisconnected) >= 1);
  CHECK(capture.count(oms::ReportType::SessionConnected) >= 2);

  reports = capture.snapshot();
  std::set<std::string> session_report_ids;
  for (const auto& report : reports) {
    CHECK(!report.report_id.empty());
    if (report.type == oms::ReportType::SessionConnected ||
        report.type == oms::ReportType::SessionDisconnected) {
      session_report_ids.insert(report.report_id);
    }
  }
  CHECK(session_report_ids.size() >= 3);
  CHECK(server.logouts() >= 1);
  CHECK(server.errors() == 0);
  CHECK(gateway.query_open_orders().empty());

  gateway.disconnect();
  CHECK(!gateway.connected());
  acceptor.stop(true);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 1) {
    dictionary_path = argv[1];
  }
  try {
    run_gateway_test();
  } catch (const std::exception& error) {
    ++failures;
    std::cerr << "unexpected exception: " << error.what() << '\n';
  }
  std::cout << "fix_gateway_tests: " << checks << " checks, " << failures << " failures\n";
  return failures == 0 ? 0 : 1;
}
