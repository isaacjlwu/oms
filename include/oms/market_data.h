#pragma once

#include "market/event.h"
#include "market/mmap_journal.h"
#include "market/preprocess/book.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace oms {

inline constexpr std::size_t kMarketDepth = md::kMaxDepth;
inline constexpr std::size_t kKlineCapacity = 16;
inline constexpr std::size_t kKlinePeriodCount = 3;

struct BookLevelView {
  std::int64_t price{0};
  std::int64_t quantity{0};
};

struct BookView {
  std::uint32_t instrument_id{0};
  std::uint16_t source_id{0};
  std::uint16_t depth{0};
  std::uint64_t update_count{0};
  std::int64_t last_trade_price{0};
  std::int64_t last_trade_quantity{0};
  std::int64_t exchange_time_ns{0};
  std::int64_t source_sequence{-1};
  bool crossed{false};
  std::size_t bid_count{0};
  std::size_t ask_count{0};
  std::array<BookLevelView, kMarketDepth> bids{};
  std::array<BookLevelView, kMarketDepth> asks{};
};

struct KLineView {
  std::int64_t period_ns{0};
  std::int64_t start_ns{0};
  std::int64_t end_ns{0};
  std::int64_t open{0};
  std::int64_t high{0};
  std::int64_t low{0};
  std::int64_t close{0};
  std::int64_t volume{0};
  std::int64_t turnover{0};
  std::uint64_t trades{0};
};

struct MarketStateView {
  std::uint32_t instrument_id{0};
  std::uint16_t source_id{0};
  std::uint64_t generation{0};
  std::uint64_t local_sequence{0};
  BookView book{};
  std::uint32_t kline_count{0};
  std::array<KLineView, kKlinePeriodCount * kKlineCapacity> klines{};
};

struct MarketDataOptions {
  std::filesystem::path normalized_directory{};
  std::filesystem::path state_directory{};
  std::size_t book_capacity{256};
  std::size_t instrument_capacity{256};
  std::int64_t state_publish_interval_ns{10'000'000};
  std::array<std::int64_t, kKlinePeriodCount> kline_periods_ns{
      1'000'000'000LL, 60'000'000'000LL, 300'000'000'000LL};
};

enum class MarketDataStatus : std::uint8_t {
  Ok = 0,
  End = 1,
  Corrupt = 2,
  Incomplete = 3,
  Error = 4,
};

struct MarketDataResult {
  MarketDataStatus status{MarketDataStatus::End};
  md::MarketEvent event{};
  std::string error{};

  bool ok() const { return status == MarketDataStatus::Ok; }
};

// Consumes the global ordered normalized stream written by market_data_feed, applies
// each event to an L2 order book and three K-line aggregators, and publishes a
// per-(source, instrument) mmap state file for read-only tools.
class MarketDataEngine {
 public:
  explicit MarketDataEngine(MarketDataOptions options);
  ~MarketDataEngine();

  MarketDataEngine(const MarketDataEngine&) = delete;
  MarketDataEngine& operator=(const MarketDataEngine&) = delete;

  bool ok() const noexcept;
  MarketDataResult next();
  bool apply(const md::MarketEvent& event);
  void flush();
  const std::string& last_error() const noexcept;
  const md::preprocess::BookManager& books() const noexcept;
  std::uint64_t consumed() const noexcept;
  std::uint64_t rejected() const noexcept;
  std::uint64_t published() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Read-only seqlock view of one instrument state file.
class MarketStateReader {
 public:
  explicit MarketStateReader(const std::filesystem::path& path);
  ~MarketStateReader();

  MarketStateReader(const MarketStateReader&) = delete;
  MarketStateReader& operator=(const MarketStateReader&) = delete;

  bool ok() const noexcept;
  bool read(MarketStateView& view, std::string* error = nullptr) const;
  const std::filesystem::path& path() const noexcept;
  const std::string& last_error() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

std::vector<std::filesystem::path> list_state_files(
    const std::filesystem::path& directory, std::uint32_t instrument_id);

std::string state_file_name(std::uint16_t source_id, std::uint32_t instrument_id);

}  // namespace oms
