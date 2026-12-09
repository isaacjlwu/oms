#include "oms/journal.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace oms {
namespace {

constexpr std::uint32_t kJournalMagic = 0x4a534d4fU;  // OMSJ
constexpr std::uint32_t kSnapshotMagic = 0x53534d4fU;  // OMSS
constexpr std::uint16_t kSchemaVersion = 2;
constexpr std::size_t kJournalHeaderSize = 24;
constexpr std::size_t kSnapshotHeaderSize = 16;
constexpr std::size_t kMaxPayloadSize = 16U * 1024U * 1024U;
constexpr std::size_t kMaxStateSize = 256U * 1024U * 1024U;
constexpr std::size_t kMaxStringSize = 1024U * 1024U;
constexpr std::size_t kMaxCollectionSize = 1000000U;
constexpr std::uint8_t kNewOrderType = 1;
constexpr std::uint8_t kCancelOrderType = 2;
constexpr std::uint8_t kExecutionReportType = 3;
constexpr std::uint8_t kCommandRecordType = 4;
constexpr std::uint8_t kRiskPlanType = 5;
constexpr std::uint8_t kGatewayResultType = 6;
constexpr std::uint8_t kMarketSnapshotType = 7;
constexpr std::uint8_t kRiskControlEventType = 8;
constexpr std::uint8_t kBrokerOrderType = 9;
constexpr std::uint8_t kBrokerSnapshotType = 10;
std::atomic<std::uint64_t> temporary_file_counter{0};

[[noreturn]] void invalid(const char* message) { throw std::runtime_error(message); }

void store16(std::byte* output, std::uint16_t value) {
  for (unsigned int shift = 0; shift < 16U; shift += 8U) {
    *output++ = static_cast<std::byte>(static_cast<std::uint8_t>((value >> shift) & 0xffU));
  }
}

void store32(std::byte* output, std::uint32_t value) {
  for (unsigned int shift = 0; shift < 32U; shift += 8U) {
    *output++ = static_cast<std::byte>(static_cast<std::uint8_t>((value >> shift) & 0xffU));
  }
}

void store64(std::byte* output, std::uint64_t value) {
  for (unsigned int shift = 0; shift < 64U; shift += 8U) {
    *output++ = static_cast<std::byte>(static_cast<std::uint8_t>((value >> shift) & 0xffULL));
  }
}

std::uint16_t load16(const std::byte* input) {
  std::uint16_t value = 0;
  for (unsigned int shift = 0; shift < 16U; shift += 8U) {
    value = static_cast<std::uint16_t>(
        value | static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(*input++) << shift));
  }
  return value;
}

std::uint32_t load32(const std::byte* input) {
  std::uint32_t value = 0;
  for (unsigned int shift = 0; shift < 32U; shift += 8U) {
    value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(*input++)) << shift;
  }
  return value;
}

std::uint64_t load64(const std::byte* input) {
  std::uint64_t value = 0;
  for (unsigned int shift = 0; shift < 64U; shift += 8U) {
    value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(*input++)) << shift;
  }
  return value;
}

class Writer {
 public:
  explicit Writer(std::size_t limit) : limit_(limit) {}

  void raw(const void* data, std::size_t size) {
    if (size > limit_ - bytes_.size()) {
      throw std::length_error("serialized data exceeds its size limit");
    }
    if (size == 0) {
      return;
    }
    const std::size_t offset = bytes_.size();
    bytes_.resize(offset + size);
    std::memcpy(bytes_.data() + offset, data, size);
  }

  void u8(std::uint8_t value) {
    const std::byte byte = static_cast<std::byte>(value);
    raw(&byte, 1);
  }

  void u16(std::uint16_t value) {
    std::array<std::byte, 2> bytes{};
    store16(bytes.data(), value);
    raw(bytes.data(), bytes.size());
  }

  void u32(std::uint32_t value) {
    std::array<std::byte, 4> bytes{};
    store32(bytes.data(), value);
    raw(bytes.data(), bytes.size());
  }

  void u64(std::uint64_t value) {
    std::array<std::byte, 8> bytes{};
    store64(bytes.data(), value);
    raw(bytes.data(), bytes.size());
  }

  void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }

  void boolean(bool value) { u8(value ? std::uint8_t{1} : std::uint8_t{0}); }

  void string(const std::string& value) {
    if (value.size() > kMaxStringSize) {
      throw std::length_error("string exceeds the serialization limit");
    }
    u32(static_cast<std::uint32_t>(value.size()));
    raw(value.data(), value.size());
  }

  std::vector<std::byte> finish() { return std::move(bytes_); }

 private:
  std::size_t limit_;
  std::vector<std::byte> bytes_;
};

class Reader {
 public:
  Reader(const std::byte* data, std::size_t size) : data_(data), size_(size) {}

  std::size_t remaining() const { return size_ - offset_; }

  std::uint8_t u8() { return std::to_integer<std::uint8_t>(take(1)[0]); }

  std::uint16_t u16() { return load16(take(2)); }

  std::uint32_t u32() { return load32(take(4)); }

  std::uint64_t u64() { return load64(take(8)); }

  std::int64_t i64() {
    const std::uint64_t bits = u64();
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (bits <= maximum) {
      return static_cast<std::int64_t>(bits);
    }
    return -1 - static_cast<std::int64_t>(std::numeric_limits<std::uint64_t>::max() - bits);
  }

  bool boolean() {
    const std::uint8_t value = u8();
    if (value > 1U) {
      invalid("invalid serialized boolean");
    }
    return value != 0U;
  }

  std::string string() {
    const std::uint32_t encoded_size = u32();
    const std::size_t size = static_cast<std::size_t>(encoded_size);
    if (size > kMaxStringSize) {
      invalid("serialized string exceeds its size limit");
    }
    if (size == 0) {
      return {};
    }
    const std::byte* bytes = take(size);
    std::string value(size, '\0');
    std::memcpy(value.data(), bytes, size);
    return value;
  }

  std::size_t count(std::size_t minimum_entry_size) {
    const std::size_t value = static_cast<std::size_t>(u32());
    if (value > kMaxCollectionSize || value > remaining() / minimum_entry_size) {
      invalid("invalid serialized collection size");
    }
    return value;
  }

  void expect_end() const {
    if (offset_ != size_) {
      invalid("trailing bytes in serialized data");
    }
  }

 private:
  const std::byte* take(std::size_t size) {
    if (size > size_ - offset_) {
      invalid("unexpected end of serialized data");
    }
    const std::byte* result = data_ + offset_;
    offset_ += size;
    return result;
  }

  const std::byte* data_;
  std::size_t size_;
  std::size_t offset_{0};
};

void write_count(Writer& writer, std::size_t count) {
  if (count > kMaxCollectionSize) {
    throw std::length_error("collection exceeds the serialization limit");
  }
  writer.u32(static_cast<std::uint32_t>(count));
}

template <typename Enum>
Enum read_enum(Reader& reader, std::uint8_t minimum, std::uint8_t maximum) {
  const std::uint8_t value = reader.u8();
  if (value < minimum || value > maximum) {
    invalid("invalid serialized enum value");
  }
  return static_cast<Enum>(value);
}

Side read_side(Reader& reader) { return read_enum<Side>(reader, 1, 2); }
Offset read_offset(Reader& reader) { return read_enum<Offset>(reader, 1, 4); }
TimeInForce read_time_in_force(Reader& reader) { return read_enum<TimeInForce>(reader, 1, 2); }
OrderPriceType read_order_price_type(Reader& reader) { return read_enum<OrderPriceType>(reader, 1, 2); }
OrderStatus read_order_status(Reader& reader) { return read_enum<OrderStatus>(reader, 1, 7); }
ReportType read_report_type(Reader& reader) { return read_enum<ReportType>(reader, 1, 9); }
RiskReason read_risk_reason(Reader& reader) { return read_enum<RiskReason>(reader, 0, 24); }
ErrorCode read_error_code(Reader& reader) { return read_enum<ErrorCode>(reader, 0, 11); }
QueryStatus read_query_status(Reader& reader) { return read_enum<QueryStatus>(reader, 1, 3); }

void write_new_order(Writer& writer, const NewOrderCommand& command) {
  writer.string(command.command_id);
  writer.string(command.order_id);
  writer.string(command.instrument_id);
  writer.u8(static_cast<std::uint8_t>(command.side));
  writer.i64(command.price);
  writer.i64(command.quantity);
  writer.i64(command.timestamp_ns);
  writer.string(command.owner_id);
  writer.string(command.account_id);
  writer.string(command.strategy_id);
  writer.u8(static_cast<std::uint8_t>(command.offset));
  writer.u8(static_cast<std::uint8_t>(command.time_in_force));
  writer.u8(static_cast<std::uint8_t>(command.price_type));
  writer.string(command.market_instrument_id);
}

NewOrderCommand read_new_order(Reader& reader) {
  NewOrderCommand command;
  command.command_id = reader.string();
  command.order_id = reader.string();
  command.instrument_id = reader.string();
  command.side = read_side(reader);
  command.price = reader.i64();
  command.quantity = reader.i64();
  command.timestamp_ns = reader.i64();
  command.owner_id = reader.string();
  command.account_id = reader.string();
  command.strategy_id = reader.string();
  command.offset = read_offset(reader);
  command.time_in_force = read_time_in_force(reader);
  command.price_type = read_order_price_type(reader);
  command.market_instrument_id = reader.string();
  return command;
}

void write_cancel_order(Writer& writer, const CancelOrderCommand& command) {
  writer.string(command.command_id);
  writer.string(command.order_id);
  writer.i64(command.timestamp_ns);
}

CancelOrderCommand read_cancel_order(Reader& reader) {
  CancelOrderCommand command;
  command.command_id = reader.string();
  command.order_id = reader.string();
  command.timestamp_ns = reader.i64();
  return command;
}

void write_execution_report(Writer& writer, const ExecutionReport& report) {
  writer.string(report.report_id);
  writer.string(report.order_id);
  writer.u8(static_cast<std::uint8_t>(report.type));
  writer.i64(report.cumulative_quantity);
  writer.i64(report.leaves_quantity);
  writer.i64(report.last_quantity);
  writer.i64(report.last_price);
  writer.i64(report.timestamp_ns);
  writer.string(report.text);
  writer.boolean(report.poss_dup);
  writer.string(report.trade_id);
}

ExecutionReport read_execution_report(Reader& reader) {
  ExecutionReport report;
  report.report_id = reader.string();
  report.order_id = reader.string();
  report.type = read_report_type(reader);
  report.cumulative_quantity = reader.i64();
  report.leaves_quantity = reader.i64();
  report.last_quantity = reader.i64();
  report.last_price = reader.i64();
  report.timestamp_ns = reader.i64();
  report.text = reader.string();
  report.poss_dup = reader.boolean();
  report.trade_id = reader.string();
  return report;
}

void write_binding(Writer& writer, const BrokerBinding& binding) {
  writer.string(binding.broker_id);
  writer.string(binding.investor_id);
  writer.string(binding.trading_day);
  writer.string(binding.order_ref);
  writer.string(binding.exchange_id);
  writer.string(binding.order_sys_id);
  writer.i64(binding.front_id);
  writer.i64(binding.session_id);
}

BrokerBinding read_binding(Reader& reader) {
  BrokerBinding binding;
  binding.broker_id = reader.string();
  binding.investor_id = reader.string();
  binding.trading_day = reader.string();
  binding.order_ref = reader.string();
  binding.exchange_id = reader.string();
  binding.order_sys_id = reader.string();
  binding.front_id = static_cast<int>(reader.i64());
  binding.session_id = static_cast<int>(reader.i64());
  return binding;
}

void write_intent(Writer& writer, const NewOrderIntent& intent) {
  write_new_order(writer, NewOrderCommand{intent.command_id, intent.order_id, intent.instrument_id,
                                          intent.side, intent.price, intent.quantity, 0,
                                          intent.owner_id, intent.account_id, intent.strategy_id,
                                          intent.offset, intent.time_in_force, intent.price_type,
                                          intent.market_instrument_id});
  write_binding(writer, intent.binding);
}

NewOrderIntent read_intent(Reader& reader) {
  const NewOrderCommand command = read_new_order(reader);
  NewOrderIntent intent{command.command_id, command.order_id, command.instrument_id, command.side,
                        command.price, command.quantity, command.owner_id, command.account_id,
                        command.strategy_id, command.offset, command.time_in_force,
                        command.price_type, command.market_instrument_id, read_binding(reader)};
  return intent;
}

void write_command(Writer& writer, const Command& command) {
  if (const auto* new_order = std::get_if<NewOrderCommand>(&command)) {
    writer.u8(kNewOrderType);
    write_new_order(writer, *new_order);
    return;
  }
  writer.u8(kCancelOrderType);
  write_cancel_order(writer, std::get<CancelOrderCommand>(command));
}

Command read_command(Reader& reader) {
  const std::uint8_t type = reader.u8();
  if (type == kNewOrderType) {
    return read_new_order(reader);
  }
  if (type == kCancelOrderType) {
    return read_cancel_order(reader);
  }
  invalid("invalid serialized command type");
}

void write_result(Writer& writer, const Result& result) {
  writer.u8(static_cast<std::uint8_t>(result.code));
  writer.u8(static_cast<std::uint8_t>(result.risk));
  writer.boolean(result.duplicate);
  writer.string(result.detail);
}

Result read_result(Reader& reader) {
  Result result;
  result.code = read_error_code(reader);
  result.risk = read_risk_reason(reader);
  result.duplicate = reader.boolean();
  result.detail = reader.string();
  return result;
}

void write_command_record(Writer& writer, const CommandRecord& record) {
  write_command(writer, record.command);
  write_result(writer, record.result);
}

CommandRecord read_command_record(Reader& reader) {
  return CommandRecord{read_command(reader), read_result(reader)};
}

void write_order(Writer& writer, const Order& order) {
  write_new_order(writer, order.command);
  writer.u8(static_cast<std::uint8_t>(order.status));
  writer.i64(order.cumulative_quantity);
  writer.i64(order.turnover);
  writer.i64(order.buy_reserved);
  writer.i64(order.close_reserved);
  writer.i64(order.margin_reserved);
  writer.i64(order.fee_reserved);
  writer.i64(order.turnover_reserved);
  write_binding(writer, order.binding);
}

Order read_order(Reader& reader) {
  Order order;
  order.command = read_new_order(reader);
  order.status = read_order_status(reader);
  order.cumulative_quantity = reader.i64();
  order.turnover = reader.i64();
  order.buy_reserved = reader.i64();
  order.close_reserved = reader.i64();
  order.margin_reserved = reader.i64();
  order.fee_reserved = reader.i64();
  order.turnover_reserved = reader.i64();
  order.binding = read_binding(reader);
  return order;
}

void write_trade(Writer& writer, const Trade& trade) {
  writer.string(trade.report_id);
  writer.string(trade.order_id);
  writer.string(trade.instrument_id);
  writer.u8(static_cast<std::uint8_t>(trade.side));
  writer.i64(trade.price);
  writer.i64(trade.quantity);
  writer.i64(trade.timestamp_ns);
  writer.string(trade.trade_id);
  writer.u8(static_cast<std::uint8_t>(trade.offset));
  writer.string(trade.owner_id);
  writer.string(trade.account_id);
  writer.string(trade.strategy_id);
}

Trade read_trade(Reader& reader) {
  Trade trade;
  trade.report_id = reader.string();
  trade.order_id = reader.string();
  trade.instrument_id = reader.string();
  trade.side = read_side(reader);
  trade.price = reader.i64();
  trade.quantity = reader.i64();
  trade.timestamp_ns = reader.i64();
  trade.trade_id = reader.string();
  trade.offset = read_offset(reader);
  trade.owner_id = reader.string();
  trade.account_id = reader.string();
  trade.strategy_id = reader.string();
  return trade;
}

void write_position_bucket(Writer& writer, const PositionBucket& bucket) {
  writer.i64(bucket.quantity);
  writer.i64(bucket.close_reserved);
}

PositionBucket read_position_bucket(Reader& reader) {
  return PositionBucket{reader.i64(), reader.i64()};
}

void write_position(Writer& writer, const Position& position) {
  write_position_bucket(writer, position.long_today);
  write_position_bucket(writer, position.long_yesterday);
  write_position_bucket(writer, position.short_today);
  write_position_bucket(writer, position.short_yesterday);
}

Position read_position(Reader& reader) {
  return Position{read_position_bucket(reader), read_position_bucket(reader),
                  read_position_bucket(reader), read_position_bucket(reader)};
}

void write_account(Writer& writer, const Account& account) {
  writer.i64(account.cash);
  writer.i64(account.buy_reserved);
  write_count(writer, account.positions.size());
  for (const auto& [id, position] : account.positions) {
    writer.string(id);
    write_position(writer, position);
  }
  writer.i64(account.margin_reserved);
  writer.i64(account.fee_reserved);
  writer.u64(account.snapshot_generation);
}

Account read_account(Reader& reader) {
  Account account;
  account.cash = reader.i64();
  account.buy_reserved = reader.i64();
  std::size_t count = reader.count(68);
  for (std::size_t index = 0; index < count; ++index) {
    std::string id = reader.string();
    if (!account.positions.emplace(std::move(id), read_position(reader)).second) {
      invalid("duplicate position key");
    }
  }
  account.margin_reserved = reader.i64();
  account.fee_reserved = reader.i64();
  account.snapshot_generation = reader.u64();
  return account;
}

void write_instrument(Writer& writer, const Instrument& instrument) {
  writer.string(instrument.id);
  writer.i64(instrument.tick_size);
  writer.i64(instrument.lot_size);
  writer.i64(instrument.reference_price);
  writer.i64(instrument.lower_limit);
  writer.i64(instrument.upper_limit);
  writer.i64(instrument.max_deviation_ticks);
  writer.i64(instrument.volume_multiple);
  writer.i64(instrument.long_margin_rate);
  writer.i64(instrument.short_margin_rate);
  writer.i64(instrument.margin_rate_scale);
  writer.i64(instrument.open_fee);
  writer.i64(instrument.close_fee);
  writer.i64(instrument.close_today_fee);
  writer.i64(instrument.close_yesterday_fee);
  writer.i64(instrument.open_fee_rate);
  writer.i64(instrument.close_fee_rate);
  writer.i64(instrument.close_today_fee_rate);
  writer.i64(instrument.close_yesterday_fee_rate);
  writer.i64(instrument.fee_rate_scale);
  writer.i64(instrument.market_max_age_ns);
  writer.boolean(instrument.require_market);
}

Instrument read_instrument(Reader& reader) {
  Instrument instrument;
  instrument.id = reader.string();
  instrument.tick_size = reader.i64();
  instrument.lot_size = reader.i64();
  instrument.reference_price = reader.i64();
  instrument.lower_limit = reader.i64();
  instrument.upper_limit = reader.i64();
  instrument.max_deviation_ticks = reader.i64();
  instrument.volume_multiple = reader.i64();
  instrument.long_margin_rate = reader.i64();
  instrument.short_margin_rate = reader.i64();
  instrument.margin_rate_scale = reader.i64();
  instrument.open_fee = reader.i64();
  instrument.close_fee = reader.i64();
  instrument.close_today_fee = reader.i64();
  instrument.close_yesterday_fee = reader.i64();
  instrument.open_fee_rate = reader.i64();
  instrument.close_fee_rate = reader.i64();
  instrument.close_today_fee_rate = reader.i64();
  instrument.close_yesterday_fee_rate = reader.i64();
  instrument.fee_rate_scale = reader.i64();
  instrument.market_max_age_ns = reader.i64();
  instrument.require_market = reader.boolean();
  return instrument;
}

void write_broker_order(Writer& writer, const BrokerOrder& order) {
  write_intent(writer, order.intent);
  writer.u8(static_cast<std::uint8_t>(order.status));
  writer.i64(order.cumulative_quantity);
  writer.i64(order.leaves_quantity);
}

BrokerOrder read_broker_order(Reader& reader) {
  BrokerOrder order;
  order.intent = read_intent(reader);
  order.status = read_order_status(reader);
  order.cumulative_quantity = reader.i64();
  order.leaves_quantity = reader.i64();
  return order;
}

void write_market(Writer& writer, const MarketSnapshot& market) {
  writer.string(market.instrument_id);
  writer.i64(market.last_price);
  writer.i64(market.bid_price);
  writer.i64(market.ask_price);
  writer.i64(market.bid_quantity);
  writer.i64(market.ask_quantity);
  writer.i64(market.upper_limit);
  writer.i64(market.lower_limit);
  writer.i64(market.exchange_time_ns);
  writer.i64(market.receive_time_ns);
  writer.i64(market.sequence);
  writer.boolean(market.replay);
}

MarketSnapshot read_market(Reader& reader) {
  MarketSnapshot market;
  market.instrument_id = reader.string();
  market.last_price = reader.i64();
  market.bid_price = reader.i64();
  market.ask_price = reader.i64();
  market.bid_quantity = reader.i64();
  market.ask_quantity = reader.i64();
  market.upper_limit = reader.i64();
  market.lower_limit = reader.i64();
  market.exchange_time_ns = reader.i64();
  market.receive_time_ns = reader.i64();
  market.sequence = reader.i64();
  market.replay = reader.boolean();
  return market;
}

void write_risk_plan(Writer& writer, const RiskPlan& plan) {
  write_new_order(writer, plan.command);
  write_result(writer, plan.result);
  writer.i64(plan.notional);
  writer.i64(plan.margin_reserve);
  writer.i64(plan.fee_reserve);
}

RiskPlan read_risk_plan(Reader& reader) {
  RiskPlan plan;
  plan.command = read_new_order(reader);
  plan.result = read_result(reader);
  plan.notional = reader.i64();
  plan.margin_reserve = reader.i64();
  plan.fee_reserve = reader.i64();
  return plan;
}

void write_gateway_result(Writer& writer, const GatewayResult& result) {
  writer.string(result.command_id);
  writer.string(result.order_id);
  writer.boolean(result.accepted);
  writer.string(result.detail);
}

GatewayResult read_gateway_result(Reader& reader) {
  GatewayResult result;
  result.command_id = reader.string();
  result.order_id = reader.string();
  result.accepted = reader.boolean();
  result.detail = reader.string();
  return result;
}

void write_risk_control(Writer& writer, const RiskControlEvent& event) {
  writer.i64(event.timestamp_ns);
  writer.string(event.scope);
  writer.string(event.key);
  writer.boolean(event.enabled);
  writer.string(event.reason);
}

RiskControlEvent read_risk_control(Reader& reader) {
  RiskControlEvent event;
  event.timestamp_ns = reader.i64();
  event.scope = reader.string();
  event.key = reader.string();
  event.enabled = reader.boolean();
  event.reason = reader.string();
  return event;
}

void write_broker_snapshot(Writer& writer, const BrokerSnapshot& snapshot) {
  writer.u64(snapshot.generation);
  writer.string(snapshot.trading_day);
  for (QueryStatus status : {snapshot.instruments_status, snapshot.margin_status, snapshot.fee_status,
                             snapshot.funds_status, snapshot.positions_status, snapshot.orders_status,
                             snapshot.trades_status}) {
    writer.u8(static_cast<std::uint8_t>(status));
  }
  write_count(writer, snapshot.instruments.size());
  for (const Instrument& instrument : snapshot.instruments) {
    write_instrument(writer, instrument);
  }
  write_account(writer, snapshot.account);
  write_count(writer, snapshot.orders.size());
  for (const BrokerOrder& order : snapshot.orders) {
    write_broker_order(writer, order);
  }
  write_count(writer, snapshot.trades.size());
  for (const Trade& trade : snapshot.trades) {
    write_trade(writer, trade);
  }
  writer.string(snapshot.error);
}

BrokerSnapshot read_broker_snapshot(Reader& reader) {
  BrokerSnapshot snapshot;
  snapshot.generation = reader.u64();
  snapshot.trading_day = reader.string();
  snapshot.instruments_status = read_query_status(reader);
  snapshot.margin_status = read_query_status(reader);
  snapshot.fee_status = read_query_status(reader);
  snapshot.funds_status = read_query_status(reader);
  snapshot.positions_status = read_query_status(reader);
  snapshot.orders_status = read_query_status(reader);
  snapshot.trades_status = read_query_status(reader);
  std::size_t count = reader.count(100);
  for (std::size_t index = 0; index < count; ++index) {
    snapshot.instruments.push_back(read_instrument(reader));
  }
  snapshot.account = read_account(reader);
  count = reader.count(100);
  for (std::size_t index = 0; index < count; ++index) {
    snapshot.orders.push_back(read_broker_order(reader));
  }
  count = reader.count(60);
  for (std::size_t index = 0; index < count; ++index) {
    snapshot.trades.push_back(read_trade(reader));
  }
  snapshot.error = reader.string();
  return snapshot;
}

std::uint8_t journal_type(const JournalPayload& payload) {
  return static_cast<std::uint8_t>(payload.index() + 1);
}

std::vector<std::byte> encode_payload(const JournalPayload& payload) {
  Writer writer(kMaxPayloadSize);
  std::visit(
      [&writer](const auto& value) {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, NewOrderCommand>) {
          write_new_order(writer, value);
        } else if constexpr (std::is_same_v<Value, CancelOrderCommand>) {
          write_cancel_order(writer, value);
        } else if constexpr (std::is_same_v<Value, ExecutionReport>) {
          write_execution_report(writer, value);
        } else if constexpr (std::is_same_v<Value, CommandRecord>) {
          write_command_record(writer, value);
        } else if constexpr (std::is_same_v<Value, RiskPlan>) {
          write_risk_plan(writer, value);
        } else if constexpr (std::is_same_v<Value, GatewayResult>) {
          write_gateway_result(writer, value);
        } else if constexpr (std::is_same_v<Value, MarketSnapshot>) {
          write_market(writer, value);
        } else if constexpr (std::is_same_v<Value, RiskControlEvent>) {
          write_risk_control(writer, value);
        } else if constexpr (std::is_same_v<Value, BrokerOrder>) {
          write_broker_order(writer, value);
        } else {
          write_broker_snapshot(writer, value);
        }
      },
      payload);
  return writer.finish();
}

JournalPayload decode_payload(std::uint8_t type, const std::byte* data, std::size_t size) {
  Reader reader(data, size);
  JournalPayload payload;
  switch (type) {
    case kNewOrderType: payload = read_new_order(reader); break;
    case kCancelOrderType: payload = read_cancel_order(reader); break;
    case kExecutionReportType: payload = read_execution_report(reader); break;
    case kCommandRecordType: payload = read_command_record(reader); break;
    case kRiskPlanType: payload = read_risk_plan(reader); break;
    case kGatewayResultType: payload = read_gateway_result(reader); break;
    case kMarketSnapshotType: payload = read_market(reader); break;
    case kRiskControlEventType: payload = read_risk_control(reader); break;
    case kBrokerOrderType: payload = read_broker_order(reader); break;
    case kBrokerSnapshotType: payload = read_broker_snapshot(reader); break;
    default: invalid("unknown journal payload type");
  }
  reader.expect_end();
  return payload;
}

std::vector<std::byte> encode_record(const JournalRecord& record) {
  const std::vector<std::byte> payload = encode_payload(record.payload);
  std::vector<std::byte> bytes(kJournalHeaderSize + payload.size());
  store32(bytes.data(), kJournalMagic);
  store16(bytes.data() + 4, kSchemaVersion);
  bytes[6] = static_cast<std::byte>(journal_type(record.payload));
  bytes[7] = std::byte{0};
  store64(bytes.data() + 8, record.sequence);
  store32(bytes.data() + 16, static_cast<std::uint32_t>(payload.size()));
  store32(bytes.data() + 20, crc32(payload.data(), payload.size()));
  if (!payload.empty()) {
    std::memcpy(bytes.data() + kJournalHeaderSize, payload.data(), payload.size());
  }
  return bytes;
}

class FileDescriptor {
 public:
  explicit FileDescriptor(int value = -1) : value_(value) {}
  ~FileDescriptor() {
    if (value_ >= 0) {
      ::close(value_);
    }
  }

  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;

  int get() const { return value_; }

  void close() {
    if (value_ >= 0 && ::close(value_) != 0) {
      value_ = -1;
      throw std::system_error(errno, std::generic_category(), "close file");
    }
    value_ = -1;
  }

 private:
  int value_;
};

void fsync_file(const std::filesystem::path& path) {
  FileDescriptor file(::open(path.c_str(), O_WRONLY | O_CLOEXEC));
  if (file.get() < 0) {
    throw std::system_error(errno, std::generic_category(), "open file for fsync");
  }
  if (::fsync(file.get()) != 0) {
    throw std::system_error(errno, std::generic_category(), "fsync file");
  }
  file.close();
}

void write_all(int descriptor, const std::byte* data, std::size_t size) {
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t count = ::write(descriptor, data + offset, size - offset);
    if (count > 0) {
      offset += static_cast<std::size_t>(count);
    } else if (count < 0 && errno == EINTR) {
      continue;
    } else {
      const int error = count == 0 ? EIO : errno;
      throw std::system_error(error, std::generic_category(), "write snapshot");
    }
  }
}

std::vector<std::byte> encode_snapshot(const OmsState& state) {
  const std::vector<std::byte> payload = serialize_state(state);
  std::vector<std::byte> bytes(kSnapshotHeaderSize + payload.size());
  store32(bytes.data(), kSnapshotMagic);
  store16(bytes.data() + 4, kSchemaVersion);
  store16(bytes.data() + 6, 0);
  store32(bytes.data() + 8, static_cast<std::uint32_t>(payload.size()));
  store32(bytes.data() + 12, crc32(payload.data(), payload.size()));
  if (!payload.empty()) {
    std::memcpy(bytes.data() + kSnapshotHeaderSize, payload.data(), payload.size());
  }
  return bytes;
}

std::vector<std::byte> read_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    throw std::runtime_error("unable to open snapshot: " + path.string());
  }
  const std::streampos end = input.tellg();
  if (end == std::streampos(-1)) {
    throw std::runtime_error("unable to determine snapshot size");
  }
  const auto signed_size = static_cast<std::streamoff>(end);
  if (signed_size < 0 || static_cast<std::uint64_t>(signed_size) > kMaxStateSize + kSnapshotHeaderSize) {
    invalid("invalid snapshot size");
  }
  const std::size_t size = static_cast<std::size_t>(signed_size);
  std::vector<std::byte> bytes(size);
  input.seekg(0);
  if (size != 0) {
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
  }
  if (!input || static_cast<std::size_t>(input.gcount()) != size) {
    throw std::runtime_error("incomplete snapshot read");
  }
  return bytes;
}

}  // namespace

std::uint32_t crc32(const std::byte* data, std::size_t size) {
  std::uint32_t crc = 0xffffffffU;
  for (std::size_t index = 0; index < size; ++index) {
    crc ^= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]));
    for (unsigned int bit = 0; bit < 8U; ++bit) {
      const std::uint32_t mask = (crc & 1U) != 0U ? 0xedb88320U : 0U;
      crc = (crc >> 1U) ^ mask;
    }
  }
  return crc ^ 0xffffffffU;
}

FileJournal::FileJournal(std::filesystem::path path, JournalMode mode, std::size_t flush_batch)
    : path_(std::move(path)), mode_(mode), flush_batch_(flush_batch) {
  if (mode_ != JournalMode::Buffered && mode_ != JournalMode::Sync) {
    throw std::invalid_argument("FileJournal requires Buffered or Sync mode");
  }
  if (mode_ == JournalMode::Buffered && flush_batch_ == 0) {
    throw std::invalid_argument("Buffered journal flush_batch must be positive");
  }
  output_.open(path_, std::ios::binary | std::ios::out | std::ios::app);
  if (!output_) {
    throw std::runtime_error("unable to open journal: " + path_.string());
  }
}

FileJournal::~FileJournal() {
  try {
    flush();
  } catch (...) {
  }
}

void FileJournal::append(const JournalRecord& record) {
  const std::vector<std::byte> bytes = encode_record(record);
  output_.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  if (!output_) {
    throw std::runtime_error("unable to write journal: " + path_.string());
  }
  ++pending_;
  if (mode_ == JournalMode::Sync || pending_ >= flush_batch_) {
    flush();
  }
}

void FileJournal::flush() {
  output_.flush();
  if (!output_) {
    throw std::runtime_error("unable to flush journal: " + path_.string());
  }
  if (mode_ == JournalMode::Sync) {
    fsync_file(path_);
  }
  pending_ = 0;
}

JournalLoadResult load_journal(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    throw std::runtime_error("unable to open journal: " + path.string());
  }
  const std::streampos end = input.tellg();
  if (end == std::streampos(-1)) {
    throw std::runtime_error("unable to determine journal size");
  }
  const auto signed_size = static_cast<std::streamoff>(end);
  if (signed_size < 0) {
    invalid("invalid journal size");
  }
  const std::uint64_t file_size = static_cast<std::uint64_t>(signed_size);
  input.seekg(0);
  if (!input) {
    throw std::runtime_error("unable to seek journal");
  }

  JournalLoadResult result;
  std::uint64_t offset = 0;
  std::uint64_t previous_sequence = 0;
  bool have_previous_sequence = false;
  while (offset < file_size) {
    const std::uint64_t remaining = file_size - offset;
    if (remaining < kJournalHeaderSize) {
      result.truncated_tail = true;
      break;
    }

    std::array<std::byte, kJournalHeaderSize> header{};
    input.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    if (!input) {
      if (input.eof()) {
        result.truncated_tail = true;
        break;
      }
      throw std::runtime_error("unable to read journal header");
    }
    if (load32(header.data()) != kJournalMagic || header[7] != std::byte{0}) {
      invalid("invalid journal header");
    }
    if (load16(header.data() + 4) != kSchemaVersion) {
      invalid("unsupported journal schema version");
    }
    const std::uint8_t type = std::to_integer<std::uint8_t>(header[6]);
    if (type < kNewOrderType || type > kBrokerSnapshotType) {
      invalid("unknown journal payload type");
    }
    const std::uint64_t sequence = load64(header.data() + 8);
    const std::uint32_t encoded_length = load32(header.data() + 16);
    const std::size_t length = static_cast<std::size_t>(encoded_length);
    if (length == 0 || length > kMaxPayloadSize) {
      invalid("invalid journal payload length");
    }
    if (remaining - kJournalHeaderSize < length) {
      result.truncated_tail = true;
      break;
    }

    std::vector<std::byte> payload(length);
    input.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(length));
    if (!input || static_cast<std::size_t>(input.gcount()) != length) {
      if (input.eof()) {
        result.truncated_tail = true;
        break;
      }
      throw std::runtime_error("unable to read journal payload");
    }
    if (load32(header.data() + 20) != crc32(payload.data(), payload.size())) {
      invalid("journal payload CRC mismatch");
    }
    if (have_previous_sequence &&
        (previous_sequence == std::numeric_limits<std::uint64_t>::max() || sequence != previous_sequence + 1)) {
      invalid("non-contiguous journal sequence");
    }
    result.records.push_back(JournalRecord{sequence, decode_payload(type, payload.data(), payload.size())});
    previous_sequence = sequence;
    have_previous_sequence = true;
    offset += kJournalHeaderSize + length;
    result.valid_bytes = offset;
  }
  return result;
}

void write_usage(Writer& writer, const TurnoverUsage& usage) {
  writer.i64(usage.actual);
  writer.i64(usage.reserved);
}

TurnoverUsage read_usage(Reader& reader) { return TurnoverUsage{reader.i64(), reader.i64()}; }

template <typename T, typename WriteValue>
void write_string_map(Writer& writer, const std::map<std::string, T, std::less<>>& values,
                      WriteValue write_value) {
  write_count(writer, values.size());
  for (const auto& [key, value] : values) {
    writer.string(key);
    write_value(value);
  }
}

template <typename T, typename ReadValue>
void read_string_map(Reader& reader, std::map<std::string, T, std::less<>>& values,
                     std::size_t minimum_entry_size, ReadValue read_value) {
  const std::size_t count = reader.count(minimum_entry_size);
  for (std::size_t index = 0; index < count; ++index) {
    std::string key = reader.string();
    if (!values.emplace(std::move(key), read_value()).second) {
      invalid("duplicate serialized map key");
    }
  }
}

void write_exposure(Writer& writer, const PositionAggregate& value) {
  for (Quantity quantity : {value.current_long, value.current_short, value.pending_open_long,
                            value.pending_open_short, value.pending_close_long,
                            value.pending_close_short, value.active_buy, value.active_sell}) {
    writer.i64(quantity);
  }
}

PositionAggregate read_exposure(Reader& reader) {
  return PositionAggregate{reader.i64(), reader.i64(), reader.i64(), reader.i64(),
                           reader.i64(), reader.i64(), reader.i64(), reader.i64()};
}

void write_outcome(Writer& writer, const RiskOutcome& outcome) {
  writer.i64(outcome.timestamp_ns);
  writer.string(outcome.account_id);
  writer.string(outcome.strategy_id);
  writer.boolean(outcome.new_order);
  writer.boolean(outcome.cancel);
  writer.boolean(outcome.rejected);
}

RiskOutcome read_outcome(Reader& reader) {
  RiskOutcome outcome;
  outcome.timestamp_ns = reader.i64();
  outcome.account_id = reader.string();
  outcome.strategy_id = reader.string();
  outcome.new_order = reader.boolean();
  outcome.cancel = reader.boolean();
  outcome.rejected = reader.boolean();
  return outcome;
}

std::vector<std::byte> serialize_state(const OmsState& state) {
  Writer writer(kMaxStateSize);
  write_account(writer, state.account);
  write_string_map(writer, state.orders, [&](const Order& order) { write_order(writer, order); });
  write_string_map(writer, state.commands, [&](const CommandRecord& record) {
    write_command_record(writer, record);
  });
  write_string_map(writer, state.reports, [&](const ExecutionReport& report) {
    write_execution_report(writer, report);
  });
  write_count(writer, state.trades.size());
  for (const Trade& trade : state.trades) {
    write_trade(writer, trade);
  }
  write_count(writer, state.reconcile_required.size());
  for (const std::string& id : state.reconcile_required) {
    writer.string(id);
  }
  writer.boolean(state.session_connected);
  write_count(writer, state.rate_timestamps.size());
  for (const TimeNs timestamp : state.rate_timestamps) {
    writer.i64(timestamp);
  }
  writer.u64(state.journal_sequence);
  writer.string(state.trading_day);
  write_usage(writer, state.daily_turnover);
  write_string_map(writer, state.owner_turnover, [&](const TurnoverUsage& value) { write_usage(writer, value); });
  write_string_map(writer, state.account_turnover, [&](const TurnoverUsage& value) { write_usage(writer, value); });
  write_string_map(writer, state.strategy_turnover, [&](const TurnoverUsage& value) { write_usage(writer, value); });
  write_string_map(writer, state.instrument_turnover, [&](const TurnoverUsage& value) { write_usage(writer, value); });
  writer.boolean(state.kill_switch.global);
  writer.string(state.kill_switch.global_reason);
  write_string_map(writer, state.kill_switch.accounts, [&](const std::string& value) { writer.string(value); });
  write_string_map(writer, state.kill_switch.strategies, [&](const std::string& value) { writer.string(value); });
  write_string_map(writer, state.markets, [&](const MarketSnapshot& value) { write_market(writer, value); });
  write_string_map(writer, state.snapshot_health, [&](const QueryStatus value) {
    writer.u8(static_cast<std::uint8_t>(value));
  });
  write_string_map(writer, state.active_orders, [&](const std::set<std::string, std::less<>>& value) {
    write_count(writer, value.size());
    for (const std::string& id : value) {
      writer.string(id);
    }
  });
  write_string_map(writer, state.exposure, [&](const PositionAggregate& value) { write_exposure(writer, value); });
  write_count(writer, state.outcomes.size());
  for (const RiskOutcome& outcome : state.outcomes) {
    write_outcome(writer, outcome);
  }
  writer.u64(state.broker_snapshot_generation);
  return writer.finish();
}

OmsState deserialize_state(const std::vector<std::byte>& bytes) {
  if (bytes.size() > kMaxStateSize) {
    invalid("serialized state exceeds its size limit");
  }
  Reader reader(bytes.data(), bytes.size());
  OmsState state;
  state.account = read_account(reader);
  read_string_map(reader, state.orders, 100, [&] { return read_order(reader); });
  read_string_map(reader, state.commands, 20, [&] { return read_command_record(reader); });
  read_string_map(reader, state.reports, 50, [&] { return read_execution_report(reader); });
  std::size_t count = reader.count(60);
  state.trades.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    state.trades.push_back(read_trade(reader));
  }
  count = reader.count(4);
  for (std::size_t index = 0; index < count; ++index) {
    if (!state.reconcile_required.insert(reader.string()).second) {
      invalid("duplicate reconcile key");
    }
  }
  state.session_connected = reader.boolean();
  count = reader.count(8);
  state.rate_timestamps.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    state.rate_timestamps.push_back(reader.i64());
  }
  state.journal_sequence = reader.u64();
  state.trading_day = reader.string();
  state.daily_turnover = read_usage(reader);
  read_string_map(reader, state.owner_turnover, 20, [&] { return read_usage(reader); });
  read_string_map(reader, state.account_turnover, 20, [&] { return read_usage(reader); });
  read_string_map(reader, state.strategy_turnover, 20, [&] { return read_usage(reader); });
  read_string_map(reader, state.instrument_turnover, 20, [&] { return read_usage(reader); });
  state.kill_switch.global = reader.boolean();
  state.kill_switch.global_reason = reader.string();
  read_string_map(reader, state.kill_switch.accounts, 8, [&] { return reader.string(); });
  read_string_map(reader, state.kill_switch.strategies, 8, [&] { return reader.string(); });
  read_string_map(reader, state.markets, 80, [&] { return read_market(reader); });
  read_string_map(reader, state.snapshot_health, 5, [&] { return read_query_status(reader); });
  read_string_map(reader, state.active_orders, 8, [&] {
    std::set<std::string, std::less<>> orders;
    const std::size_t size = reader.count(4);
    for (std::size_t index = 0; index < size; ++index) {
      if (!orders.insert(reader.string()).second) {
        invalid("duplicate active order key");
      }
    }
    return orders;
  });
  read_string_map(reader, state.exposure, 68, [&] { return read_exposure(reader); });
  count = reader.count(20);
  state.outcomes.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    state.outcomes.push_back(read_outcome(reader));
  }
  state.broker_snapshot_generation = reader.u64();
  reader.expect_end();
  return state;
}

void write_snapshot(const std::filesystem::path& path, const OmsState& state) {
  const std::vector<std::byte> bytes = encode_snapshot(state);
  std::filesystem::path temporary;
  int descriptor = -1;
  for (;;) {
    temporary = path;
    temporary += ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
                 std::to_string(temporary_file_counter.fetch_add(1));
    descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (descriptor >= 0 || errno != EEXIST) {
      break;
    }
  }
  if (descriptor < 0) {
    throw std::system_error(errno, std::generic_category(), "create snapshot temporary file");
  }
  FileDescriptor file(descriptor);
  struct TemporaryFileGuard {
    std::filesystem::path path;
    bool published{false};
    ~TemporaryFileGuard() {
      if (!published) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
      }
    }
  } guard{temporary};

  write_all(file.get(), bytes.data(), bytes.size());
  if (::fsync(file.get()) != 0) {
    throw std::system_error(errno, std::generic_category(), "fsync snapshot temporary file");
  }
  file.close();
  std::filesystem::rename(temporary, path);
  guard.published = true;
}

OmsState read_snapshot(const std::filesystem::path& path) {
  const std::vector<std::byte> bytes = read_file(path);
  if (bytes.size() < kSnapshotHeaderSize || load32(bytes.data()) != kSnapshotMagic ||
      load16(bytes.data() + 6) != 0) {
    invalid("invalid snapshot header");
  }
  if (load16(bytes.data() + 4) != kSchemaVersion) {
    invalid("unsupported snapshot schema version");
  }
  const std::size_t payload_size = static_cast<std::size_t>(load32(bytes.data() + 8));
  if (payload_size > kMaxStateSize || payload_size != bytes.size() - kSnapshotHeaderSize) {
    invalid("invalid snapshot payload length");
  }
  if (load32(bytes.data() + 12) != crc32(bytes.data() + kSnapshotHeaderSize, payload_size)) {
    invalid("snapshot CRC mismatch");
  }
  const std::vector<std::byte> payload(bytes.begin() + static_cast<std::ptrdiff_t>(kSnapshotHeaderSize), bytes.end());
  return deserialize_state(payload);
}

std::uint64_t state_hash(const OmsState& state) {
  const std::vector<std::byte> bytes = serialize_state(state);
  std::uint64_t hash = 14695981039346656037ULL;
  for (const std::byte byte : bytes) {
    hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(byte));
    hash *= 1099511628211ULL;
  }
  return hash;
}

}  // namespace oms
