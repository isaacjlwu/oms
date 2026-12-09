#include "oms/fix_gateway.h"

#include "Application.h"
#include "Dictionary.h"
#include "FileStore.h"
#include "FixValues.h"
#include "MessageStore.h"
#include "Session.h"
#include "SessionSettings.h"
#include "SocketInitiator.h"
#include "fix44/ExecutionReport.h"
#include "fix44/NewOrderSingle.h"
#include "fix44/OrderCancelReject.h"
#include "fix44/OrderCancelRequest.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace oms {
namespace {

std::atomic<std::uint64_t> next_gateway_instance{1};

TimeNs now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool parse_integer(std::string_view text, std::int64_t& value) {
  if (text.empty()) {
    return false;
  }

  const auto decimal = text.find('.');
  auto whole = text;
  if (decimal != std::string_view::npos) {
    whole = text.substr(0, decimal);
    const auto fraction = text.substr(decimal + 1);
    if (fraction.empty() ||
        std::any_of(fraction.begin(), fraction.end(), [](char digit) { return digit != '0'; })) {
      return false;
    }
  }
  if (!whole.empty() && whole.front() == '+') {
    whole.remove_prefix(1);
  }
  if (whole.empty()) {
    return false;
  }

  const auto result = std::from_chars(whole.data(), whole.data() + whole.size(), value);
  return result.ec == std::errc{} && result.ptr == whole.data() + whole.size();
}

bool read_integer(const FIX::FieldMap& fields, int tag, Quantity& value, bool nonnegative = true) {
  if (!fields.isSetField(tag)) {
    return false;
  }
  const auto& text = fields.getField(tag);
  if (!parse_integer(text, value)) {
    return false;
  }
  return !nonnegative || value >= 0;
}

bool read_optional_integer(const FIX::FieldMap& fields, int tag, Quantity& value,
                           bool nonnegative = true) {
  if (!fields.isSetField(tag)) {
    value = 0;
    return true;
  }
  return read_integer(fields, tag, value, nonnegative);
}

bool read_character(const FIX::FieldMap& fields, int tag, char& value) {
  if (!fields.isSetField(tag)) {
    return false;
  }
  const auto& text = fields.getField(tag);
  if (text.size() != 1) {
    return false;
  }
  value = text.front();
  return true;
}

bool read_timestamp(const FIX::FieldMap& fields, int tag, TimeNs& value) {
  if (!fields.isSetField(tag)) {
    return false;
  }
  FIX::UtcTimeStampField field(tag);
  fields.getField(field);
  const auto timestamp = field.getValue();
  const auto seconds = static_cast<std::int64_t>(timestamp.getTimeT());
  const auto nanoseconds = static_cast<std::int64_t>(timestamp.getNanosecond());
  constexpr std::int64_t nanos_per_second = 1000000000;
  if (seconds < 0 ||
      seconds > (std::numeric_limits<TimeNs>::max() - nanoseconds) / nanos_per_second) {
    throw FIX::IncorrectDataFormat(tag, fields.getField(tag));
  }
  value = seconds * nanos_per_second + nanoseconds;
  return true;
}

TimeNs message_timestamp(const FIX::Message& message, bool poss_dup) {
  TimeNs value = 0;
  if (read_timestamp(message, FIX::FIELD::TransactTime, value)) {
    return value;
  }
  if (poss_dup && read_timestamp(message.getHeader(), FIX::FIELD::OrigSendingTime, value)) {
    return value;
  }
  if (read_timestamp(message.getHeader(), FIX::FIELD::SendingTime, value)) {
    return value;
  }
  return now_ns();
}

bool read_poss_dup(const FIX::Header& header, bool& poss_dup) {
  if (!header.isSetField(FIX::FIELD::PossDupFlag)) {
    poss_dup = false;
    return true;
  }
  const auto& value = header.getField(FIX::FIELD::PossDupFlag);
  if (value == "Y") {
    poss_dup = true;
    return true;
  }
  if (value == "N") {
    poss_dup = false;
    return true;
  }
  return false;
}

std::string optional_string(const FIX::FieldMap& fields, int tag) {
  return fields.isSetField(tag) ? fields.getField(tag) : std::string{};
}

std::string local_order_id(const FIX::Message& message) {
  const auto orig_cl_ord_id = optional_string(message, FIX::FIELD::OrigClOrdID);
  if (!orig_cl_ord_id.empty()) {
    return orig_cl_ord_id;
  }
  const auto cl_ord_id = optional_string(message, FIX::FIELD::ClOrdID);
  if (!cl_ord_id.empty()) {
    return cl_ord_id;
  }
  return optional_string(message, FIX::FIELD::OrderID);
}

ReportType execution_report_type(char exec_type, char ord_status) {
  switch (exec_type) {
    case FIX::ExecType_PARTIAL_FILL:
    case FIX::ExecType_FILL:
    case FIX::ExecType_TRADE:
      if (ord_status == FIX::OrdStatus_PARTIALLY_FILLED || ord_status == FIX::OrdStatus_FILLED) {
        return ReportType::Trade;
      }
      break;
    case FIX::ExecType_CANCELED:
      if (ord_status == FIX::OrdStatus_CANCELED) {
        return ReportType::Canceled;
      }
      break;
    case FIX::ExecType_PENDING_CANCEL:
      if (ord_status == FIX::OrdStatus_PENDING_CANCEL) {
        return ReportType::CancelAccepted;
      }
      break;
    case FIX::ExecType_REJECTED:
      if (ord_status == FIX::OrdStatus_REJECTED) {
        return ReportType::Rejected;
      }
      break;
    case FIX::ExecType_NEW:
      if (ord_status == FIX::OrdStatus_NEW) {
        return ReportType::Accepted;
      }
      break;
    default:
      break;
  }
  throw FIX::IncorrectTagValue(FIX::FIELD::ExecType);
}

void append_fingerprint_part(std::string& fingerprint, std::string_view value) {
  fingerprint += std::to_string(value.size());
  fingerprint += ':';
  fingerprint += value;
  fingerprint += '|';
}

std::string report_fingerprint(const ExecutionReport& report, std::string_view broker_order_id) {
  std::string fingerprint;
  append_fingerprint_part(fingerprint, report.order_id);
  append_fingerprint_part(fingerprint, broker_order_id);
  append_fingerprint_part(fingerprint,
                          std::to_string(static_cast<unsigned int>(report.type)));
  append_fingerprint_part(fingerprint, std::to_string(report.cumulative_quantity));
  append_fingerprint_part(fingerprint, std::to_string(report.leaves_quantity));
  append_fingerprint_part(fingerprint, std::to_string(report.last_quantity));
  append_fingerprint_part(fingerprint, std::to_string(report.last_price));
  append_fingerprint_part(fingerprint, report.text);
  append_fingerprint_part(fingerprint, std::to_string(report.timestamp_ns));
  return fingerprint;
}

std::string message_sequence_key(const FIX::Message& message, const FIX::SessionID& session_id) {
  const auto sequence = optional_string(message.getHeader(), FIX::FIELD::MsgSeqNum);
  return session_id.toString() + ":" + (sequence.empty() ? "no-sequence" : sequence);
}

}  // namespace

class QuickFixGateway::Impl final : public FIX::Application {
 public:
  explicit Impl(QuickFixConfig config)
      : config_(std::move(config)),
        session_id_(FIX::BeginString_FIX44, config_.sender_comp_id, config_.target_comp_id),
        instance_id_(next_gateway_instance.fetch_add(1, std::memory_order_relaxed)) {}

  bool connect() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (initiator_ != nullptr) {
      return true;
    }
    if (config_.host.empty() || config_.port == 0 || config_.sender_comp_id.empty() ||
        config_.target_comp_id.empty() || config_.fix44_xml_path.empty()) {
      return false;
    }

    try {
      FIX::Dictionary defaults;
      defaults.setString(FIX::CONNECTION_TYPE, "initiator");
      defaults.setString(FIX::SOCKET_CONNECT_HOST, config_.host);
      defaults.setInt(FIX::SOCKET_CONNECT_PORT, static_cast<int>(config_.port));
      defaults.setBool(FIX::SOCKET_NODELAY, true);
      defaults.setInt(FIX::HEARTBTINT, 1);
      defaults.setInt(FIX::RECONNECT_INTERVAL, 1);
      defaults.setInt(FIX::LOGON_TIMEOUT, 2);
      defaults.setInt(FIX::LOGOUT_TIMEOUT, 2);
      defaults.setBool(FIX::NON_STOP_SESSION, true);
      defaults.setBool(FIX::USE_DATA_DICTIONARY, true);
      defaults.setString(FIX::DATA_DICTIONARY, config_.fix44_xml_path);
      defaults.setBool(FIX::CHECK_LATENCY, false);
      defaults.setBool(FIX::RESET_ON_LOGON, false);
      defaults.setBool(FIX::RESET_ON_LOGOUT, false);
      defaults.setBool(FIX::RESET_ON_DISCONNECT, false);
      defaults.setBool(FIX::PERSIST_MESSAGES, true);

      FIX::Dictionary session;
      session.setString(FIX::BEGINSTRING, FIX::BeginString_FIX44);
      session.setString(FIX::SENDERCOMPID, config_.sender_comp_id);
      session.setString(FIX::TARGETCOMPID, config_.target_comp_id);
      FIX::SessionSettings settings;
      settings.set(defaults);
      settings.set(session_id_, session);

      std::unique_ptr<FIX::MessageStoreFactory> store_factory;
      if (config_.file_store_directory.empty()) {
        store_factory = std::make_unique<FIX::MemoryStoreFactory>();
      } else {
        std::filesystem::create_directories(config_.file_store_directory);
        store_factory = std::make_unique<FIX::FileStoreFactory>(config_.file_store_directory);
      }
      auto initiator = std::make_unique<FIX::SocketInitiator>(*this, *store_factory, settings);
      stopping_.store(false, std::memory_order_release);
      initiator->start();
      store_factory_ = std::move(store_factory);
      initiator_ = std::move(initiator);
      return true;
    } catch (...) {
      connected_.store(false, std::memory_order_release);
      initiator_.reset();
      store_factory_.reset();
      return false;
    }
  }

  void disconnect() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stopping_.store(true, std::memory_order_release);
    auto store_factory = std::move(store_factory_);
    auto initiator = std::move(initiator_);
    if (initiator != nullptr) {
      try {
        initiator->stop(true);
      } catch (...) {
      }
    }
    mark_disconnected("local disconnect");
    initiator.reset();
    store_factory.reset();
  }

  bool connected() const { return connected_.load(std::memory_order_acquire); }

  bool send_new(const NewOrderIntent& intent) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (initiator_ == nullptr || !connected() || intent.order_id.empty() ||
        intent.instrument_id.empty()) {
      return false;
    }

    try {
      FIX44::NewOrderSingle message(FIX::ClOrdID(intent.order_id),
                                    FIX::Side(intent.side == Side::Buy ? FIX::Side_BUY : FIX::Side_SELL),
                                    FIX::TransactTime(), FIX::OrdType(FIX::OrdType_LIMIT));
      message.set(FIX::HandlInst('1'));
      message.set(FIX::Symbol(intent.instrument_id));
      message.setField(FIX::FIELD::OrderQty, std::to_string(intent.quantity));
      message.setField(FIX::FIELD::Price, std::to_string(intent.price));
      if (!FIX::Session::sendToTarget(message, session_id_)) {
        return false;
      }
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      order_intents_[intent.order_id] = intent;
      return true;
    } catch (...) {
      return false;
    }
  }

  bool send_cancel(const CancelOrderIntent& intent) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (initiator_ == nullptr || !connected() || intent.command_id.empty() || intent.order_id.empty()) {
      return false;
    }

    try {
      NewOrderIntent original;
      {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        const auto found = order_intents_.find(intent.order_id);
        if (found != order_intents_.end()) {
          original = found->second;
        }
      }
      const auto side = original.order_id.empty() || original.side == Side::Buy ? FIX::Side_BUY : FIX::Side_SELL;
      FIX44::OrderCancelRequest message(FIX::OrigClOrdID(intent.order_id), FIX::ClOrdID(intent.command_id),
                                        FIX::Side(side), FIX::TransactTime());
      if (!original.instrument_id.empty()) {
        message.set(FIX::Symbol(original.instrument_id));
        message.setField(FIX::FIELD::OrderQty, std::to_string(original.quantity));
      }
      return FIX::Session::sendToTarget(message, session_id_);
    } catch (...) {
      return false;
    }
  }

  OpenOrderQueryResult query_open_orders() {
    return OpenOrderQueryResult{QueryStatus::Unsupported, {}, "QuickFIX order query is unsupported"};
  }

  void set_report_handler(ReportHandler handler) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    handler_ = std::move(handler);
  }

 private:
  struct ReportIdentity {
    std::string fingerprint;
    std::string report_id;
  };

  void onCreate(const FIX::SessionID&) override {}

  void onLogon(const FIX::SessionID& session_id) override {
    if (session_id != session_id_ || stopping_.load(std::memory_order_acquire)) {
      return;
    }
    if (!connected_.exchange(true, std::memory_order_acq_rel)) {
      emit_session_event(ReportType::SessionConnected, session_id, "session connected");
    }
  }

  void onLogout(const FIX::SessionID& session_id) override {
    if (session_id == session_id_) {
      mark_disconnected("session disconnected");
    }
  }

  void toAdmin(FIX::Message&, const FIX::SessionID&) override {}
  void toApp(FIX::Message&, const FIX::SessionID&) override EXCEPT(FIX::DoNotSend) {}

  void fromAdmin(const FIX::Message&, const FIX::SessionID&) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::RejectLogon) {}

  void fromApp(const FIX::Message& message, const FIX::SessionID& session_id) override
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue,
             FIX::UnsupportedMessageType) {
    try {
      const auto type = optional_string(message.getHeader(), FIX::FIELD::MsgType);
      if (type == FIX::MsgType_ExecutionReport) {
        parse_execution_report(message, session_id);
      } else if (type == FIX::MsgType_OrderCancelReject) {
        parse_cancel_reject(message, session_id);
      }
    } catch (const std::exception& error) {
      emit_invalid(message, session_id, error.what());
    } catch (...) {
      emit_invalid(message, session_id, "unknown parsing error");
    }
  }

  void parse_execution_report(const FIX::Message& message, const FIX::SessionID& session_id) {
    ExecutionReport report;
    report.order_id = local_order_id(message);
    if (report.order_id.empty()) {
      throw FIX::FieldNotFound(FIX::FIELD::ClOrdID);
    }
    if (!read_poss_dup(message.getHeader(), report.poss_dup)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::PossDupFlag,
                                     optional_string(message.getHeader(), FIX::FIELD::PossDupFlag));
    }
    report.timestamp_ns = message_timestamp(message, report.poss_dup);

    char exec_type = 0;
    char ord_status = 0;
    if (!read_character(message, FIX::FIELD::ExecType, exec_type)) {
      throw FIX::FieldNotFound(FIX::FIELD::ExecType);
    }
    if (!read_character(message, FIX::FIELD::OrdStatus, ord_status)) {
      throw FIX::FieldNotFound(FIX::FIELD::OrdStatus);
    }
    if (!read_integer(message, FIX::FIELD::CumQty, report.cumulative_quantity)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::CumQty, optional_string(message, FIX::FIELD::CumQty));
    }
    if (!read_integer(message, FIX::FIELD::LeavesQty, report.leaves_quantity)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::LeavesQty, optional_string(message, FIX::FIELD::LeavesQty));
    }
    if (!read_optional_integer(message, FIX::FIELD::LastQty, report.last_quantity)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::LastQty, optional_string(message, FIX::FIELD::LastQty));
    }
    if (!read_optional_integer(message, FIX::FIELD::LastPx, report.last_price)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::LastPx, optional_string(message, FIX::FIELD::LastPx));
    }
    if (report.leaves_quantity >
        std::numeric_limits<Quantity>::max() - report.cumulative_quantity) {
      throw FIX::IncorrectTagValue(FIX::FIELD::CumQty);
    }

    report.type = execution_report_type(exec_type, ord_status);
    report.text = optional_string(message, FIX::FIELD::Text);
    const auto exec_id = optional_string(message, FIX::FIELD::ExecID);
    const auto broker_order_id = optional_string(message, FIX::FIELD::OrderID);
    auto fingerprint = report_fingerprint(report, broker_order_id);
    append_fingerprint_part(fingerprint, std::string(1, exec_type));
    append_fingerprint_part(fingerprint, std::string(1, ord_status));
    const auto key = exec_id.empty() ? "8:" + message_sequence_key(message, session_id) : "exec:" + exec_id;
    report.report_id = allocate_report_id(key, exec_id, fingerprint);
    emit_report(report);
  }

  void parse_cancel_reject(const FIX::Message& message, const FIX::SessionID& session_id) {
    ExecutionReport report;
    report.type = ReportType::CancelRejected;
    report.order_id = local_order_id(message);
    if (report.order_id.empty() || optional_string(message, FIX::FIELD::OrigClOrdID).empty()) {
      throw FIX::FieldNotFound(FIX::FIELD::OrigClOrdID);
    }
    if (!read_poss_dup(message.getHeader(), report.poss_dup)) {
      throw FIX::IncorrectDataFormat(FIX::FIELD::PossDupFlag,
                                     optional_string(message.getHeader(), FIX::FIELD::PossDupFlag));
    }
    report.timestamp_ns = message_timestamp(message, report.poss_dup);
    char ord_status = 0;
    if (!read_character(message, FIX::FIELD::OrdStatus, ord_status)) {
      throw FIX::FieldNotFound(FIX::FIELD::OrdStatus);
    }
    report.text = optional_string(message, FIX::FIELD::Text);
    const auto fingerprint = report_fingerprint(report, optional_string(message, FIX::FIELD::OrderID));
    report.report_id = allocate_report_id("9:" + message_sequence_key(message, session_id), "", fingerprint);
    emit_report(report);
  }

  std::string allocate_report_id(const std::string& key, const std::string& preferred,
                                 const std::string& fingerprint) {
    std::lock_guard<std::mutex> lock(report_id_mutex_);
    auto& identities = report_identities_[key];
    for (const auto& identity : identities) {
      if (identity.fingerprint == fingerprint) {
        return identity.report_id;
      }
    }

    const auto candidate = preferred.empty() ? "fix:" + key : preferred;
    used_report_ids_.insert(candidate);
    identities.push_back(ReportIdentity{fingerprint, candidate});
    return candidate;
  }

  std::string unique_session_report_id(std::string_view kind) {
    std::lock_guard<std::mutex> lock(report_id_mutex_);
    std::string candidate;
    do {
      candidate = std::string(kind) + ":" + std::to_string(instance_id_) + ":" +
                  std::to_string(++next_report_id_);
    } while (used_report_ids_.find(candidate) != used_report_ids_.end());
    used_report_ids_.insert(candidate);
    return candidate;
  }

  void emit_session_event(ReportType type, const FIX::SessionID& session_id, std::string text) noexcept {
    try {
      ExecutionReport report;
      report.report_id = unique_session_report_id(type == ReportType::SessionConnected
                                                      ? "session-connected"
                                                      : "session-disconnected");
      report.type = type;
      report.timestamp_ns = now_ns();
      report.text = std::move(text) + ": " + session_id.toString();
      emit_report(report);
    } catch (...) {
    }
  }

  void mark_disconnected(std::string reason) noexcept {
    if (connected_.exchange(false, std::memory_order_acq_rel)) {
      emit_session_event(ReportType::SessionDisconnected, session_id_, std::move(reason));
    }
  }

  void emit_invalid(const FIX::Message& message, const FIX::SessionID& session_id,
                    std::string_view detail) noexcept {
    try {
      ExecutionReport report;
      report.type = ReportType::Rejected;
      report.order_id = local_order_id(message);
      report.poss_dup = optional_string(message.getHeader(), FIX::FIELD::PossDupFlag) == "Y";
      report.timestamp_ns = message_timestamp(message, report.poss_dup);
      report.text = "InvalidReport: " + std::string(detail);
      const auto fingerprint = report_fingerprint(report, optional_string(message, FIX::FIELD::OrderID));
      report.report_id = allocate_report_id("invalid:" + message_sequence_key(message, session_id), "",
                                            fingerprint);
      emit_report(report);
    } catch (...) {
    }
  }

  void emit_report(const ExecutionReport& report) noexcept {
    try {
      ReportHandler handler;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        handler = handler_;
      }
      if (handler) {
        handler(report);
      }
    } catch (...) {
    }
  }

  QuickFixConfig config_;
  FIX::SessionID session_id_;
  std::uint64_t instance_id_;
  std::atomic<bool> connected_{false};
  std::atomic<bool> stopping_{false};
  std::mutex lifecycle_mutex_;
  std::mutex state_mutex_;
  std::mutex report_id_mutex_;
  ReportHandler handler_;
  std::map<std::string, NewOrderIntent, std::less<>> order_intents_;
  std::map<std::string, std::vector<ReportIdentity>, std::less<>> report_identities_;
  std::set<std::string, std::less<>> used_report_ids_;
  std::uint64_t next_report_id_{0};
  std::unique_ptr<FIX::MessageStoreFactory> store_factory_;
  std::unique_ptr<FIX::SocketInitiator> initiator_;
};

QuickFixGateway::QuickFixGateway(QuickFixConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

QuickFixGateway::~QuickFixGateway() { disconnect(); }

bool QuickFixGateway::connect() { return impl_->connect(); }

void QuickFixGateway::disconnect() { impl_->disconnect(); }

bool QuickFixGateway::connected() const { return impl_->connected(); }

bool QuickFixGateway::send_new(const NewOrderIntent& intent) { return impl_->send_new(intent); }

bool QuickFixGateway::send_cancel(const CancelOrderIntent& intent) { return impl_->send_cancel(intent); }

OpenOrderQueryResult QuickFixGateway::query_open_orders() { return impl_->query_open_orders(); }

void QuickFixGateway::set_report_handler(ReportHandler handler) { impl_->set_report_handler(std::move(handler)); }

}  // namespace oms
