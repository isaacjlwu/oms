#include "oms/journal.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using oms::CancelOrderCommand;
using oms::CommandRecord;
using oms::ExecutionReport;
using oms::FileJournal;
using oms::JournalMode;
using oms::JournalPayload;
using oms::JournalRecord;
using oms::NewOrderCommand;
using oms::OmsState;

constexpr std::size_t kHeaderSize = 24;

#define CHECK(expression)                                                       \
  do {                                                                          \
    if (!(expression)) {                                                        \
      throw std::runtime_error(std::string(__FILE__) + ":" +                  \
                               std::to_string(__LINE__) +                       \
                               ": check failed: " #expression);                 \
    }                                                                           \
  } while (false)

#define CHECK_THROWS(expression)                                                \
  do {                                                                          \
    bool check_throws_caught = false;                                           \
    try {                                                                       \
      (void)(expression);                                                       \
    } catch (const std::exception&) {                                            \
      check_throws_caught = true;                                               \
    }                                                                           \
    CHECK(check_throws_caught);                                                 \
  } while (false)

class TemporaryDirectory {
 public:
  explicit TemporaryDirectory(const std::string& name) {
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    for (;;) {
      path_ = fs::temp_directory_path() /
              ("oms-journal-" + name + "-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
               std::to_string(static_cast<long long>(stamp)) + "-" + std::to_string(counter.fetch_add(1)));
      if (fs::create_directory(path_)) {
        return;
      }
      if (!fs::exists(path_)) {
        throw std::runtime_error("unable to create temporary test directory");
      }
    }
  }

  ~TemporaryDirectory() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }

  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

NewOrderCommand sample_new_order() {
  NewOrderCommand command;
  command.command_id = "command-new-1";
  command.order_id = "order-1";
  command.instrument_id = "IF2601";
  command.side = oms::Side::Buy;
  command.price = -1234500;
  command.quantity = 17;
  command.timestamp_ns = 1700000000123456789LL;
  return command;
}

CancelOrderCommand sample_cancel_order() {
  CancelOrderCommand command;
  command.command_id = "command-cancel-1";
  command.order_id = "order-1";
  command.timestamp_ns = 1700000001123456789LL;
  return command;
}

ExecutionReport sample_report() {
  ExecutionReport report;
  report.report_id = "report-1";
  report.order_id = "order-1";
  report.type = oms::ReportType::Trade;
  report.cumulative_quantity = 7;
  report.leaves_quantity = 10;
  report.last_quantity = 7;
  report.last_price = 1234600;
  report.timestamp_ns = 1700000002123456789LL;
  report.text = "partial \xE4\xBA\xA4\xE6\x98\x93";
  report.poss_dup = true;
  return report;
}

std::vector<JournalRecord> sample_records() {
  oms::RiskPlan plan;
  plan.command = sample_new_order();
  plan.result = oms::Result{};
  plan.notional = 100000;
  plan.margin_reserve = 10000;
  plan.fee_reserve = 20;
  oms::MarketSnapshot market;
  market.instrument_id = "IF2601";
  market.last_price = 100;
  market.bid_price = 99;
  market.ask_price = 101;
  market.bid_quantity = 5;
  market.ask_quantity = 6;
  market.receive_time_ns = 1000;
  market.sequence = 9;
  market.replay = true;
  oms::BrokerOrder external;
  external.intent = oms::NewOrderIntent{"command-new-1", "order-1", "IF2601", oms::Side::Buy,
                                        100, 17, "owner", "account", "strategy",
                                        oms::Offset::Open, oms::TimeInForce::IOC,
                                        oms::OrderPriceType::Limit, "IF2601", {}};
  external.intent.binding.order_ref = "42";
  external.intent.binding.order_sys_id = "100";
  external.status = oms::OrderStatus::Accepted;
  external.leaves_quantity = 17;
  oms::BrokerSnapshot snapshot;
  snapshot.generation = 7;
  snapshot.trading_day = "20261127";
  snapshot.instruments_status = oms::QueryStatus::Complete;
  snapshot.margin_status = oms::QueryStatus::Complete;
  snapshot.fee_status = oms::QueryStatus::Complete;
  snapshot.funds_status = oms::QueryStatus::Complete;
  snapshot.positions_status = oms::QueryStatus::Complete;
  snapshot.orders_status = oms::QueryStatus::Complete;
  snapshot.trades_status = oms::QueryStatus::Complete;
  snapshot.account.cash = 123456;
  snapshot.orders.push_back(external);
  return {
      JournalRecord{1, JournalPayload{sample_new_order()}},
      JournalRecord{2, JournalPayload{sample_cancel_order()}},
      JournalRecord{3, JournalPayload{sample_report()}},
      JournalRecord{4, JournalPayload{CommandRecord{sample_new_order(), oms::Result{}}}},
      JournalRecord{5, JournalPayload{plan}},
      JournalRecord{6, JournalPayload{oms::GatewayResult{"command-new-1", "order-1", true, "ok"}}},
      JournalRecord{7, JournalPayload{market}},
      JournalRecord{8, JournalPayload{oms::RiskControlEvent{1001, "account", "account", true, "test"}}},
      JournalRecord{9, JournalPayload{external}},
      JournalRecord{10, JournalPayload{snapshot}},
  };
}

OmsState sample_state() {
  OmsState state;
  state.account.cash = 998877665544LL;
  state.account.buy_reserved = 123456789LL;
  state.account.positions.emplace("IF2601", oms::Position{{100, 10}, {20, 10}, {}, {}});
  state.account.positions.emplace("rb2601", oms::Position{{}, {}, {2, 1}, {5, 0}});

  oms::Order order;
  order.command = sample_new_order();
  order.status = oms::OrderStatus::PartiallyFilled;
  order.cumulative_quantity = 7;
  order.turnover = 8642200;
  order.buy_reserved = 4321100;
  order.close_reserved = 2;
  order.margin_reserved = 4000000;
  order.fee_reserved = 321100;
  order.turnover_reserved = 4321100;
  order.binding.order_ref = "42";
  order.binding.order_sys_id = "100";
  state.orders.emplace("order-1", order);

  CommandRecord new_record;
  new_record.command = sample_new_order();
  new_record.result.code = oms::ErrorCode::Ok;
  new_record.result.risk = oms::RiskReason::None;
  new_record.result.duplicate = false;
  new_record.result.detail = "accepted";
  state.commands.emplace("command-new-1", new_record);

  CommandRecord cancel_record;
  cancel_record.command = sample_cancel_order();
  cancel_record.result.code = oms::ErrorCode::RiskRejected;
  cancel_record.result.risk = oms::RiskReason::InsufficientPosition;
  cancel_record.result.duplicate = true;
  cancel_record.result.detail = "duplicate cancel";
  state.commands.emplace("command-cancel-1", cancel_record);

  state.reports.emplace("report-1", sample_report());

  oms::Trade first;
  first.report_id = "report-1";
  first.order_id = "order-1";
  first.instrument_id = "IF2601";
  first.side = oms::Side::Buy;
  first.price = 1234600;
  first.quantity = 7;
  first.timestamp_ns = 1700000002123456789LL;
  state.trades.push_back(first);
  oms::Trade second = first;
  second.report_id = "report-2";
  second.order_id = "order-2";
  second.instrument_id = "rb2601";
  second.side = oms::Side::Sell;
  second.price = -3201;
  second.quantity = 3;
  second.timestamp_ns = -1700000003123456789LL;
  state.trades.push_back(second);

  state.reconcile_required.insert("order-1");
  state.reconcile_required.insert("order-2");
  state.session_connected = true;
  state.rate_timestamps = {1700000000000000000LL, 1700000000000000001LL};
  state.journal_sequence = 0xfedcba9876543210ULL;
  state.trading_day = "20261127";
  state.daily_turnover = {1234, 567};
  state.account_turnover["account"] = {12, 34};
  state.kill_switch.accounts["account"] = "test";
  state.markets["IF2601"] = oms::MarketSnapshot{"IF2601", 100, 99, 101, 5, 6, 110, 90,
                                                 999, 1000, 1, true};
  state.snapshot_health["orders"] = oms::QueryStatus::Complete;
  state.active_orders["account\x1f" "IF2601"].insert("order-1");
  state.exposure["account\x1f" "IF2601"] = {120, 0, 10, 0, 2, 0, 1, 0};
  state.outcomes.push_back(oms::RiskOutcome{1000, "account", "strategy", true, false, false});
  state.broker_snapshot_generation = 7;
  return state;
}

std::uint32_t read32(const std::vector<std::byte>& bytes, std::size_t offset) {
  std::uint32_t value = 0;
  for (unsigned int shift = 0; shift < 32U; shift += 8U) {
    value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes.at(offset + shift / 8U))) << shift;
  }
  return value;
}

void write32(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
  for (unsigned int shift = 0; shift < 32U; shift += 8U) {
    bytes.at(offset + shift / 8U) =
        static_cast<std::byte>(static_cast<std::uint8_t>((value >> shift) & 0xffU));
  }
}

void write64(std::vector<std::byte>& bytes, std::size_t offset, std::uint64_t value) {
  for (unsigned int shift = 0; shift < 64U; shift += 8U) {
    bytes.at(offset + shift / 8U) =
        static_cast<std::byte>(static_cast<std::uint8_t>((value >> shift) & 0xffULL));
  }
}

std::size_t record_size(const std::vector<std::byte>& bytes, std::size_t offset) {
  return kHeaderSize + static_cast<std::size_t>(read32(bytes, offset + 16));
}

void write_file(const fs::path& path, const std::vector<std::byte>& bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!bytes.empty()) {
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  output.flush();
  CHECK(output.good());
}

std::vector<std::byte> read_file(const fs::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  CHECK(input.good());
  const std::streamoff size = static_cast<std::streamoff>(input.tellg());
  CHECK(size >= 0);
  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  if (!bytes.empty()) {
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
  }
  CHECK(input.good());
  CHECK(static_cast<std::size_t>(input.gcount()) == bytes.size());
  return bytes;
}

void test_crc32() {
  const char text[] = "123456789";
  const auto* data = reinterpret_cast<const std::byte*>(text);
  CHECK(oms::crc32(data, std::strlen(text)) == 0xcbf43926U);
  CHECK(oms::crc32(nullptr, 0) == 0U);
}

void test_journal_roundtrip_and_flush_modes() {
  TemporaryDirectory temporary("roundtrip");
  const auto records = sample_records();
  const fs::path buffered_path = temporary.path() / "buffered.journal";
  {
    FileJournal journal(buffered_path, JournalMode::Buffered, 2);
    journal.append(records[0]);
    journal.append(records[1]);
    const auto flushed = oms::load_journal(buffered_path);
    CHECK(flushed.records.size() == 2);
    CHECK(flushed.records[0] == records[0]);
    CHECK(flushed.records[1] == records[1]);
    CHECK(!flushed.truncated_tail);
    for (std::size_t index = 2; index < records.size(); ++index) {
      journal.append(records[index]);
    }
  }
  const auto buffered = oms::load_journal(buffered_path);
  CHECK(buffered.records.size() == records.size());
  for (std::size_t index = 0; index < records.size() && index < buffered.records.size(); ++index) {
    if (buffered.records[index] != records[index]) {
      std::cerr << "journal roundtrip mismatch at payload " << records[index].payload.index() << '\n';
    }
    CHECK(buffered.records[index] == records[index]);
  }
  CHECK(!buffered.truncated_tail);
  CHECK(buffered.valid_bytes == fs::file_size(buffered_path));

  const fs::path sync_path = temporary.path() / "sync.journal";
  {
    FileJournal journal(sync_path, JournalMode::Sync);
    journal.append(records[0]);
    CHECK(oms::load_journal(sync_path).records.size() == 1);
    journal.append(records[1]);
    const auto synced = oms::load_journal(sync_path);
    CHECK(synced.records.size() == 2);
    CHECK(synced.records[1] == records[1]);
    for (std::size_t index = 2; index < records.size(); ++index) {
      journal.append(records[index]);
    }
    journal.flush();
  }
  CHECK(oms::load_journal(sync_path).records == records);
}

void test_empty_and_truncated_journal() {
  TemporaryDirectory temporary("truncation");
  const fs::path empty_path = temporary.path() / "empty.journal";
  write_file(empty_path, {});
  const auto empty = oms::load_journal(empty_path);
  CHECK(empty.records.empty());
  CHECK(!empty.truncated_tail);
  CHECK(empty.valid_bytes == 0);

  const fs::path full_path = temporary.path() / "full.journal";
  {
    FileJournal journal(full_path, JournalMode::Buffered, 3);
    for (const auto& record : sample_records()) {
      journal.append(record);
    }
  }
  const std::vector<std::byte> full = read_file(full_path);
  const std::size_t first_size = record_size(full, 0);

  std::vector<std::byte> partial_header = full;
  partial_header.resize(first_size + 7);
  const fs::path header_path = temporary.path() / "partial-header.journal";
  write_file(header_path, partial_header);
  const auto header = oms::load_journal(header_path);
  CHECK(header.records.size() == 1);
  CHECK(header.records[0] == sample_records()[0]);
  CHECK(header.truncated_tail);
  CHECK(header.valid_bytes == first_size);

  std::vector<std::byte> partial_payload = full;
  partial_payload.resize(full.size() - 3);
  const fs::path payload_path = temporary.path() / "partial-payload.journal";
  write_file(payload_path, partial_payload);
  const auto payload = oms::load_journal(payload_path);
  CHECK(payload.records.size() == sample_records().size() - 1);
  CHECK(payload.truncated_tail);
  std::size_t final_record_offset = 0;
  for (std::size_t index = 0; index + 1 < sample_records().size(); ++index) {
    final_record_offset += record_size(full, final_record_offset);
  }
  CHECK(payload.valid_bytes == final_record_offset);
}

void test_corrupt_journal_rejected() {
  TemporaryDirectory temporary("corruption");
  const fs::path path = temporary.path() / "journal.bin";
  {
    FileJournal journal(path, JournalMode::Buffered, 1);
    for (const auto& record : sample_records()) {
      journal.append(record);
    }
  }
  const std::vector<std::byte> valid = read_file(path);
  const std::size_t second = record_size(valid, 0);

  std::vector<std::byte> crc = valid;
  crc[second + kHeaderSize + 1] ^= std::byte{0x01};
  write_file(path, crc);
  CHECK_THROWS(oms::load_journal(path));

  std::vector<std::byte> version = valid;
  version[4] = std::byte{3};
  version[5] = std::byte{0};
  write_file(path, version);
  CHECK_THROWS(oms::load_journal(path));

  std::vector<std::byte> length = valid;
  write32(length, 16, 0xffffffffU);
  write_file(path, length);
  CHECK_THROWS(oms::load_journal(path));

  std::vector<std::byte> zero_length = valid;
  write32(zero_length, 16, 0);
  write_file(path, zero_length);
  CHECK_THROWS(oms::load_journal(path));

  std::vector<std::byte> sequence = valid;
  write64(sequence, second + 8, 3);
  write_file(path, sequence);
  CHECK_THROWS(oms::load_journal(path));

  std::vector<std::byte> reserved = valid;
  reserved[7] = std::byte{1};
  write_file(path, reserved);
  CHECK_THROWS(oms::load_journal(path));
}

void test_state_roundtrip_and_hash() {
  const OmsState state = sample_state();
  const std::vector<std::byte> encoded = oms::serialize_state(state);
  CHECK(encoded == oms::serialize_state(state));
  const OmsState decoded = oms::deserialize_state(encoded);
  CHECK(decoded == state);
  CHECK(oms::serialize_state(decoded) == encoded);
  CHECK(oms::state_hash(decoded) == oms::state_hash(state));

  std::uint64_t expected_hash = 14695981039346656037ULL;
  for (const std::byte byte : encoded) {
    expected_hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(byte));
    expected_hash *= 1099511628211ULL;
  }
  CHECK(oms::state_hash(state) == expected_hash);

  OmsState changed = state;
  changed.trades[0].quantity += 1;
  CHECK(oms::state_hash(changed) != oms::state_hash(state));

  std::vector<std::byte> trailing = encoded;
  trailing.push_back(std::byte{0});
  CHECK_THROWS(oms::deserialize_state(trailing));

  std::vector<std::byte> bad_collection = encoded;
  write32(bad_collection, 16, 0xffffffffU);
  CHECK_THROWS(oms::deserialize_state(bad_collection));

  std::vector<std::byte> bad_string = encoded;
  write32(bad_string, 20, 0xffffffffU);
  CHECK_THROWS(oms::deserialize_state(bad_string));

  OmsState toggled_state = state;
  toggled_state.session_connected = !state.session_connected;
  const auto toggled = oms::serialize_state(toggled_state);
  std::size_t boolean_offset = encoded.size();
  for (std::size_t index = 0; index < encoded.size(); ++index) {
    if (encoded[index] != toggled[index]) {
      boolean_offset = index;
      break;
    }
  }
  CHECK(boolean_offset < encoded.size());
  std::vector<std::byte> bad_boolean = encoded;
  bad_boolean[boolean_offset] = std::byte{2};
  CHECK_THROWS(oms::deserialize_state(bad_boolean));
}

void test_snapshot_atomic_replacement_and_validation() {
  TemporaryDirectory temporary("snapshot");
  const fs::path path = temporary.path() / "state.snapshot";
  const OmsState initial = sample_state();
  oms::write_snapshot(path, initial);
  CHECK(oms::read_snapshot(path) == initial);

  OmsState replacement = initial;
  replacement.account.cash = -42;
  replacement.account.positions.clear();
  replacement.session_connected = false;
  replacement.journal_sequence = 99;
  oms::write_snapshot(path, replacement);
  CHECK(oms::read_snapshot(path) == replacement);
  for (const auto& entry : fs::directory_iterator(temporary.path())) {
    CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
  }

  const std::vector<std::byte> valid = read_file(path);
  std::vector<std::byte> version = valid;
  version[4] = std::byte{9};
  version[5] = std::byte{0};
  write_file(path, version);
  CHECK_THROWS(oms::read_snapshot(path));

  std::vector<std::byte> tampered = valid;
  tampered.back() ^= std::byte{0x80};
  write_file(path, tampered);
  CHECK_THROWS(oms::read_snapshot(path));

  std::vector<std::byte> length = valid;
  write32(length, 8, 0xffffffffU);
  write_file(path, length);
  CHECK_THROWS(oms::read_snapshot(path));

  oms::write_snapshot(path, initial);
  CHECK(oms::read_snapshot(path) == initial);
}

}  // namespace

int main() {
  const std::vector<std::pair<std::string, std::function<void()>>> tests{
      {"CRC32 IEEE", test_crc32},
      {"journal payload roundtrip and flush modes", test_journal_roundtrip_and_flush_modes},
      {"empty journal and truncated tail", test_empty_and_truncated_journal},
      {"corrupt journal rejection", test_corrupt_journal_rejected},
      {"state roundtrip and deterministic hash", test_state_roundtrip_and_hash},
      {"snapshot atomic replacement and validation", test_snapshot_atomic_replacement_and_validation},
  };
  try {
    for (const auto& [name, test] : tests) {
      test();
      std::cout << "PASS: " << name << '\n';
    }
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
  std::cout << "All journal tests passed\n";
  return 0;
}
