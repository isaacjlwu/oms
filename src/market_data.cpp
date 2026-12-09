#include "oms/market_data.h"

#include "market/preprocess/aggregate.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace oms {
namespace {

namespace pp = md::preprocess;

constexpr char kStateMagic[8] = {'M', 'D', 'S', 'T', 'A', 'T', 'E', '1'};
constexpr std::uint32_t kStateVersion = 1;

struct StateLevelDisk {
  std::int64_t price{0};
  std::int64_t quantity{0};
};

struct StateBookDisk {
  std::uint32_t instrument_id{0};
  std::uint16_t source_id{0};
  std::uint16_t depth{0};
  std::uint64_t update_count{0};
  std::int64_t last_trade_price{0};
  std::int64_t last_trade_quantity{0};
  std::int64_t exchange_time_ns{0};
  std::int64_t source_sequence{-1};
  std::uint8_t crossed{0};
  std::uint8_t reserved[7]{};
  StateLevelDisk bids[kMarketDepth]{};
  StateLevelDisk asks[kMarketDepth]{};
  std::uint32_t bid_count{0};
  std::uint32_t ask_count{0};
};

struct StateKlineDisk {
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

struct StateSlotDisk {
  std::uint64_t local_sequence{0};
  StateBookDisk book{};
  std::uint32_t kline_count{0};
  std::uint32_t crc32{0};
  StateKlineDisk klines[kKlinePeriodCount * kKlineCapacity]{};
};

struct alignas(64) StateFileDisk {
  char magic[8]{};
  std::uint32_t version{0};
  std::uint32_t header_size{0};
  std::uint32_t instrument_id{0};
  std::uint16_t source_id{0};
  std::uint16_t kline_period_count{0};
  std::uint32_t kline_capacity{0};
  std::uint32_t reserved{0};
  std::uint64_t generation{0};
  std::uint32_t active_slot{0};
  std::uint32_t reserved2{0};
  StateSlotDisk slots[2]{};
};

static_assert(offsetof(StateFileDisk, generation) % 8 == 0);
static_assert(offsetof(StateFileDisk, active_slot) % 4 == 0);

std::int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::uint32_t slot_crc(StateSlotDisk& slot) {
  slot.crc32 = 0;
  return md::segment_crc32(reinterpret_cast<const std::uint8_t*>(&slot), sizeof(slot));
}

class StateWriter {
 public:
  StateWriter(const std::filesystem::path& path, std::uint32_t instrument_id,
              std::uint16_t source_id)
      : path_(path), instrument_id_(instrument_id), source_id_(source_id) {
    std::error_code error;
    std::filesystem::create_directories(path_.parent_path(), error);
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0) {
      error_ = "open state file failed: " + std::string(std::strerror(errno));
      return;
    }
    if (::ftruncate(fd_, static_cast<off_t>(sizeof(StateFileDisk))) != 0) {
      error_ = "ftruncate state file failed";
      return;
    }
    void* mapped = ::mmap(nullptr, sizeof(StateFileDisk), PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd_, 0);
    if (mapped == MAP_FAILED) {
      error_ = "mmap state file failed: " + std::string(std::strerror(errno));
      return;
    }
    file_ = static_cast<StateFileDisk*>(mapped);
    *file_ = StateFileDisk{};
    std::memcpy(file_->magic, kStateMagic, sizeof(kStateMagic));
    file_->version = kStateVersion;
    file_->header_size = sizeof(StateFileDisk);
    file_->instrument_id = instrument_id_;
    file_->source_id = source_id_;
    file_->kline_period_count = static_cast<std::uint16_t>(kKlinePeriodCount);
    file_->kline_capacity = static_cast<std::uint32_t>(kKlineCapacity);
    ok_ = true;
  }

  ~StateWriter() { close(); }

  bool ok() const noexcept { return ok_; }
  const std::string& error() const noexcept { return error_; }

  bool publish(const MarketStateView& view) {
    if (!ok_) return false;
    std::atomic_ref<std::uint64_t> generation(file_->generation);
    const std::uint64_t current = generation.load(std::memory_order_relaxed) & ~1ULL;
    generation.store(current + 1, std::memory_order_release);
    const std::uint32_t slot_index =
        std::atomic_ref<std::uint32_t>(file_->active_slot)
            .load(std::memory_order_relaxed) ^
        1U;
    auto& slot = file_->slots[slot_index & 1U];
    slot = StateSlotDisk{};
    slot.local_sequence = view.local_sequence;
    slot.book.instrument_id = view.book.instrument_id;
    slot.book.source_id = view.book.source_id;
    slot.book.depth = view.book.depth;
    slot.book.update_count = view.book.update_count;
    slot.book.last_trade_price = view.book.last_trade_price;
    slot.book.last_trade_quantity = view.book.last_trade_quantity;
    slot.book.exchange_time_ns = view.book.exchange_time_ns;
    slot.book.source_sequence = view.book.source_sequence;
    slot.book.crossed = view.book.crossed ? 1 : 0;
    slot.book.bid_count = static_cast<std::uint32_t>(view.book.bid_count);
    slot.book.ask_count = static_cast<std::uint32_t>(view.book.ask_count);
    for (std::size_t index = 0; index < kMarketDepth; ++index) {
      slot.book.bids[index] = {view.book.bids[index].price,
                               view.book.bids[index].quantity};
      slot.book.asks[index] = {view.book.asks[index].price,
                               view.book.asks[index].quantity};
    }
    slot.kline_count = std::min<std::uint32_t>(
        view.kline_count,
        static_cast<std::uint32_t>(kKlinePeriodCount * kKlineCapacity));
    for (std::size_t index = 0; index < slot.kline_count; ++index) {
      const auto& source = view.klines[index];
      auto& target = slot.klines[index];
      target.period_ns = source.period_ns;
      target.start_ns = source.start_ns;
      target.end_ns = source.end_ns;
      target.open = source.open;
      target.high = source.high;
      target.low = source.low;
      target.close = source.close;
      target.volume = source.volume;
      target.turnover = source.turnover;
      target.trades = source.trades;
    }
    slot.crc32 = slot_crc(slot);
    std::atomic_ref<std::uint32_t>(file_->active_slot)
        .store(slot_index & 1U, std::memory_order_release);
    generation.store(current + 2, std::memory_order_release);
    return true;
  }

  void flush() {
    if (file_ != nullptr) ::msync(file_, sizeof(StateFileDisk), MS_SYNC);
  }

  void close() noexcept {
    if (file_ != nullptr) {
      ::msync(file_, sizeof(StateFileDisk), MS_SYNC);
      ::munmap(file_, sizeof(StateFileDisk));
      file_ = nullptr;
    }
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    ok_ = false;
  }

 private:
  std::filesystem::path path_{};
  std::uint32_t instrument_id_{0};
  std::uint16_t source_id_{0};
  int fd_{-1};
  StateFileDisk* file_{nullptr};
  bool ok_{false};
  std::string error_{};
};

struct BarRing {
  std::array<pp::Bar, kKlineCapacity> bars{};
  std::size_t count{0};
  std::size_t head{0};

  void push(const pp::Bar& bar) {
    if (count < bars.size()) {
      bars[count++] = bar;
    } else {
      bars[head] = bar;
      head = (head + 1) % bars.size();
    }
  }

  template <typename Callback>
  void for_each(Callback&& callback) const {
    if (count < bars.size()) {
      for (std::size_t index = 0; index < count; ++index) callback(bars[index]);
    } else {
      for (std::size_t index = head; index < bars.size(); ++index) callback(bars[index]);
      for (std::size_t index = 0; index < head; ++index) callback(bars[index]);
    }
  }
};

struct InstrumentState {
  std::array<BarRing, kKlinePeriodCount> rings{};
  std::int64_t last_publish_ns{0};
  std::uint64_t last_local_sequence{0};
  std::uint16_t last_source{0};
  bool active{false};
};

void append_kline(MarketStateView& view, const pp::Bar& bar, std::int64_t period_ns) {
  if (view.kline_count >= view.klines.size()) return;
  auto& out = view.klines[view.kline_count++];
  out.period_ns = period_ns;
  out.start_ns = bar.start_ns;
  out.end_ns = bar.end_ns;
  out.open = bar.open;
  out.high = bar.high;
  out.low = bar.low;
  out.close = bar.close;
  out.volume = bar.volume;
  out.turnover = bar.turnover;
  out.trades = bar.trade_count;
}

std::uint64_t writer_key(std::uint16_t source_id, std::uint32_t instrument_id) {
  return (static_cast<std::uint64_t>(source_id) << 32U) | instrument_id;
}

}  // namespace

std::string state_file_name(std::uint16_t source_id,
                            std::uint32_t instrument_id) {
  std::ostringstream out;
  out << "state_" << std::hex << std::setfill('0') << std::setw(4) << source_id
      << '_' << std::setw(8) << instrument_id << ".bin";
  return out.str();
}

std::vector<std::filesystem::path> list_state_files(
    const std::filesystem::path& directory, std::uint32_t instrument_id) {
  std::vector<std::filesystem::path> files;
  std::error_code error;
  if (!std::filesystem::is_directory(directory, error)) return files;
  std::ostringstream suffix;
  suffix << '_' << std::hex << std::setfill('0') << std::setw(8) << instrument_id
         << ".bin";
  const std::string wanted = suffix.str();
  for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
    if (error) break;
    if (!entry.is_regular_file(error)) continue;
    const std::string name = entry.path().filename().string();
    if (name.rfind("state_", 0) != 0) continue;
    if (name.size() < wanted.size() ||
        name.compare(name.size() - wanted.size(), wanted.size(), wanted) != 0) {
      continue;
    }
    files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

struct MarketStateReader::Impl {
  explicit Impl(const std::filesystem::path& input) : path(input) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      error = "open state file failed: " + std::string(std::strerror(errno));
      return;
    }
    struct stat status {};
    if (::fstat(fd, &status) != 0 ||
        status.st_size < static_cast<off_t>(sizeof(StateFileDisk))) {
      error = "state file is smaller than its header";
      ::close(fd);
      return;
    }
    void* mapped = ::mmap(nullptr, sizeof(StateFileDisk), PROT_READ, MAP_SHARED, fd, 0);
    const int saved_errno = errno;
    ::close(fd);
    if (mapped == MAP_FAILED) {
      error = "mmap state file failed: " + std::string(std::strerror(saved_errno));
      return;
    }
    file = static_cast<const StateFileDisk*>(mapped);
    if (std::memcmp(file->magic, kStateMagic, sizeof(kStateMagic)) != 0 ||
        file->version != kStateVersion ||
        file->header_size != sizeof(StateFileDisk) ||
        file->kline_capacity != kKlineCapacity ||
        file->kline_period_count != kKlinePeriodCount) {
      error = "invalid state file header";
      ::munmap(mapped, sizeof(StateFileDisk));
      file = nullptr;
      return;
    }
    ok = true;
  }

  ~Impl() {
    if (file != nullptr) ::munmap(const_cast<StateFileDisk*>(file), sizeof(StateFileDisk));
  }

  std::filesystem::path path{};
  const StateFileDisk* file{nullptr};
  bool ok{false};
  std::string error{};
};

MarketStateReader::MarketStateReader(const std::filesystem::path& path)
    : impl_(std::make_unique<Impl>(path)) {}
MarketStateReader::~MarketStateReader() = default;

bool MarketStateReader::ok() const noexcept { return impl_->ok; }

const std::filesystem::path& MarketStateReader::path() const noexcept {
  return impl_->path;
}

const std::string& MarketStateReader::last_error() const noexcept {
  return impl_->error;
}

bool MarketStateReader::read(MarketStateView& view, std::string* error) const {
  if (!impl_->ok) {
    if (error != nullptr) *error = impl_->error;
    return false;
  }
  const auto& file = *impl_->file;
  auto& generation = const_cast<std::uint64_t&>(file.generation);
  auto& active_slot = const_cast<std::uint32_t&>(file.active_slot);
  for (int attempt = 0; attempt < 100; ++attempt) {
    const auto first = std::atomic_ref<std::uint64_t>(generation)
                           .load(std::memory_order_acquire);
    if ((first & 1ULL) != 0) continue;
    const auto slot_index = std::atomic_ref<std::uint32_t>(active_slot)
                                .load(std::memory_order_acquire);
    if (slot_index > 1U) {
      if (error != nullptr) *error = "invalid active slot";
      return false;
    }
    StateSlotDisk slot = file.slots[slot_index];
    const auto second = std::atomic_ref<std::uint64_t>(generation)
                            .load(std::memory_order_acquire);
    if (first != second) continue;
    const auto crc = slot.crc32;
    slot.crc32 = 0;
    if (md::segment_crc32(reinterpret_cast<const std::uint8_t*>(&slot),
                          sizeof(slot)) != crc) {
      continue;
    }

    view = MarketStateView{};
    view.instrument_id = slot.book.instrument_id;
    view.source_id = slot.book.source_id;
    view.generation = second;
    view.local_sequence = slot.local_sequence;
    view.book.instrument_id = slot.book.instrument_id;
    view.book.source_id = slot.book.source_id;
    view.book.depth = slot.book.depth;
    view.book.update_count = slot.book.update_count;
    view.book.last_trade_price = slot.book.last_trade_price;
    view.book.last_trade_quantity = slot.book.last_trade_quantity;
    view.book.exchange_time_ns = slot.book.exchange_time_ns;
    view.book.source_sequence = slot.book.source_sequence;
    view.book.crossed = slot.book.crossed != 0;
    view.book.bid_count = slot.book.bid_count;
    view.book.ask_count = slot.book.ask_count;
    for (std::size_t index = 0; index < kMarketDepth; ++index) {
      view.book.bids[index] = {slot.book.bids[index].price,
                               slot.book.bids[index].quantity};
      view.book.asks[index] = {slot.book.asks[index].price,
                               slot.book.asks[index].quantity};
    }
    view.kline_count = std::min<std::uint32_t>(
        slot.kline_count, static_cast<std::uint32_t>(view.klines.size()));
    for (std::size_t index = 0; index < view.kline_count; ++index) {
      const auto& source = slot.klines[index];
      auto& target = view.klines[index];
      target.period_ns = source.period_ns;
      target.start_ns = source.start_ns;
      target.end_ns = source.end_ns;
      target.open = source.open;
      target.high = source.high;
      target.low = source.low;
      target.close = source.close;
      target.volume = source.volume;
      target.turnover = source.turnover;
      target.trades = source.trades;
    }
    return true;
  }
  if (error != nullptr) *error = "state is being updated";
  return false;
}

struct MarketDataEngine::Impl {
  explicit Impl(MarketDataOptions input)
      : options(std::move(input)), books(options.book_capacity),
        reader(options.normalized_directory, md::SegmentStreamKind::Normalized) {
    ok = reader.ok();
    for (std::size_t index = 0; index < kKlinePeriodCount; ++index) {
      aggregators[index] = std::make_unique<pp::TradeAggregator>(
          options.instrument_capacity, options.kline_periods_ns[index]);
    }
    std::error_code error;
    if (!options.state_directory.empty()) {
      std::filesystem::create_directories(options.state_directory, error);
      if (error) {
        this->error = "cannot create state directory: " + error.message();
        ok = false;
      }
    }
  }

  ~Impl() {
    try {
      flush();
    } catch (...) {
    }
  }

  bool publish_state(std::uint16_t source_id, std::uint32_t instrument_id) {
    const auto* book = books.find(instrument_id, source_id);
    if (book == nullptr) return false;
    auto& state = instruments[instrument_id];
    state.last_source = source_id;
    state.active = true;

    MarketStateView view;
    view.instrument_id = book->instrument_id;
    view.source_id = book->source_id;
    view.local_sequence = state.last_local_sequence;
    view.book.instrument_id = book->instrument_id;
    view.book.source_id = book->source_id;
    view.book.depth = book->depth;
    view.book.update_count = book->update_count;
    view.book.last_trade_price = book->last_trade_price;
    view.book.last_trade_quantity = book->last_trade_quantity;
    view.book.exchange_time_ns = book->exchange_time_ns;
    view.book.source_sequence = book->source_sequence;
    view.book.crossed = book->crossed;
    view.book.bid_count = book->bid_depth;
    view.book.ask_count = book->ask_depth;
    for (std::size_t index = 0; index < kMarketDepth; ++index) {
      view.book.bids[index] = {book->bids[index].price, book->bids[index].quantity};
      view.book.asks[index] = {book->asks[index].price, book->asks[index].quantity};
    }
    for (std::size_t period = 0; period < kKlinePeriodCount; ++period) {
      state.rings[period].for_each([&](const pp::Bar& bar) {
        append_kline(view, bar, options.kline_periods_ns[period]);
      });
      if (const auto* current = aggregators[period]->current(instrument_id)) {
        append_kline(view, *current, options.kline_periods_ns[period]);
      }
    }

    const auto key = writer_key(source_id, instrument_id);
    auto iterator = writers.find(key);
    if (iterator == writers.end()) {
      const auto path = options.state_directory / state_file_name(source_id, instrument_id);
      auto writer = std::make_unique<StateWriter>(path, instrument_id, source_id);
      if (!writer->ok()) {
        error = writer->error();
        return false;
      }
      iterator = writers.emplace(key, std::move(writer)).first;
    }
    if (!iterator->second->publish(view)) {
      error = "publish state failed";
      return false;
    }
    ++published;
    return true;
  }

  void flush() {
    for (auto& [instrument_id, state] : instruments) {
      if (state.active) publish_state(state.last_source, instrument_id);
    }
    for (auto& [key, writer] : writers) {
      (void)key;
      writer->flush();
    }
  }

  MarketDataOptions options{};
  pp::BookManager books;
  std::array<std::unique_ptr<pp::TradeAggregator>, kKlinePeriodCount> aggregators{};
  std::unordered_map<std::uint32_t, InstrumentState> instruments{};
  std::unordered_map<std::uint64_t, std::unique_ptr<StateWriter>> writers{};
  md::SegmentStreamReader reader;
  std::uint64_t consumed{0};
  std::uint64_t rejected{0};
  std::uint64_t published{0};
  bool ok{false};
  std::string error{};
};

MarketDataEngine::MarketDataEngine(MarketDataOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}
MarketDataEngine::~MarketDataEngine() = default;

bool MarketDataEngine::ok() const noexcept { return impl_->ok; }

const std::string& MarketDataEngine::last_error() const noexcept {
  return impl_->error;
}

const pp::BookManager& MarketDataEngine::books() const noexcept {
  return impl_->books;
}

std::uint64_t MarketDataEngine::consumed() const noexcept { return impl_->consumed; }
std::uint64_t MarketDataEngine::rejected() const noexcept { return impl_->rejected; }
std::uint64_t MarketDataEngine::published() const noexcept { return impl_->published; }

MarketDataResult MarketDataEngine::next() {
  MarketDataResult result;
  auto reading = impl_->reader.next();
  if (reading.status == md::SegmentReadStatus::Ok) {
    if (reading.frame.header.capture_kind !=
            static_cast<std::uint8_t>(md::SegmentCaptureKind::Normalized) ||
        reading.frame.payload.size() != sizeof(md::MarketEvent)) {
      result.status = MarketDataStatus::Corrupt;
      result.error = "normalized frame has an unexpected payload";
      return result;
    }
    std::memcpy(&result.event, reading.frame.payload.data(), sizeof(result.event));
    apply(result.event);
    result.status = MarketDataStatus::Ok;
    return result;
  }
  if (reading.status == md::SegmentReadStatus::Empty ||
      reading.status == md::SegmentReadStatus::End) {
    result.status = MarketDataStatus::End;
    return result;
  }
  if (reading.status == md::SegmentReadStatus::Incomplete) {
    result.status = MarketDataStatus::Incomplete;
    result.error = reading.error;
    return result;
  }
  result.status = MarketDataStatus::Corrupt;
  result.error = reading.error;
  return result;
}

bool MarketDataEngine::apply(const md::MarketEvent& event) {
  const auto update = impl_->books.apply(event);
  if (update.error != pp::BookError::None) ++impl_->rejected;

  auto& state = impl_->instruments[event.instrument_id];
  state.last_source = event.source_id;
  state.last_local_sequence = event.local_sequence;
  state.active = true;

  if (event.kind == md::EventKind::Trade) {
    for (std::size_t index = 0; index < kKlinePeriodCount; ++index) {
      const auto aggregate = impl_->aggregators[index]->apply(event);
      if (aggregate.status == pp::AggregateStatus::BarClosed) {
        state.rings[index].push(aggregate.closed_bar);
      }
    }
  }
  ++impl_->consumed;

  const auto now = steady_now_ns();
  if (impl_->options.state_publish_interval_ns <= 0 ||
      now - state.last_publish_ns >= impl_->options.state_publish_interval_ns) {
    state.last_publish_ns = now;
    impl_->publish_state(event.source_id, event.instrument_id);
  }
  return true;
}

void MarketDataEngine::flush() { impl_->flush(); }

}  // namespace oms
