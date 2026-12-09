#pragma once

#include "oms/domain.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <variant>
#include <vector>

namespace oms {

enum class JournalMode : std::uint8_t { Memory = 1, Buffered = 2, Sync = 3 };
using JournalPayload = std::variant<NewOrderCommand, CancelOrderCommand, ExecutionReport,
                                    CommandRecord, RiskPlan, GatewayResult, MarketSnapshot,
                                    RiskControlEvent, BrokerOrder, BrokerSnapshot>;

struct JournalRecord {
  std::uint64_t sequence{0};
  JournalPayload payload;
  bool operator==(const JournalRecord&) const = default;
};

class Journal {
 public:
  virtual ~Journal() = default;
  virtual JournalMode mode() const = 0;
  virtual void append(const JournalRecord& record) = 0;
  virtual void flush() = 0;
};

class MemoryJournal final : public Journal {
 public:
  JournalMode mode() const override { return JournalMode::Memory; }
  void append(const JournalRecord& record) override { records.push_back(record); }
  void flush() override {}
  std::vector<JournalRecord> records;
};

class FileJournal final : public Journal {
 public:
  FileJournal(std::filesystem::path path, JournalMode mode, std::size_t flush_batch = 64);
  ~FileJournal() override;
  JournalMode mode() const override { return mode_; }
  void append(const JournalRecord& record) override;
  void flush() override;

 private:
  std::filesystem::path path_;
  JournalMode mode_;
  std::size_t flush_batch_;
  std::size_t pending_{0};
  std::ofstream output_;
};

struct JournalLoadResult {
  std::vector<JournalRecord> records;
  bool truncated_tail{false};
  std::uint64_t valid_bytes{0};
};

JournalLoadResult load_journal(const std::filesystem::path& path);
void write_snapshot(const std::filesystem::path& path, const OmsState& state);
OmsState read_snapshot(const std::filesystem::path& path);
std::vector<std::byte> serialize_state(const OmsState& state);
OmsState deserialize_state(const std::vector<std::byte>& bytes);
std::uint64_t state_hash(const OmsState& state);
std::uint32_t crc32(const std::byte* data, std::size_t size);

}  // namespace oms
