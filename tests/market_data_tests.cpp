#include "oms/market_data.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

#define CHECK_TRUE(expression)                                                   \
  do {                                                                           \
    if (!(expression)) {                                                         \
      throw std::runtime_error(std::string(__FILE__) + ":" +                   \
                               std::to_string(__LINE__) +                        \
                               ": check failed: " #expression);                  \
    }                                                                            \
  } while (false)

namespace fs = std::filesystem;

std::uint32_t next_local_sequence = 1;

md::MarketEvent base_event(md::EventKind kind, std::uint32_t instrument,
                           std::uint16_t source, std::int64_t exchange_ns) {
  md::MarketEvent event{};
  event.kind = kind;
  event.protocol = md::Protocol::Custom;
  event.continuity = md::Continuity::Strict;
  event.source_id = source;
  event.instrument_id = instrument;
  event.local_sequence = next_local_sequence++;
  event.source_sequence = static_cast<std::int64_t>(event.local_sequence);
  event.exchange_time_ns = exchange_ns;
  event.receive_time_ns = exchange_ns + 10;
  event.price_scale = 10000;
  event.quantity_scale = 1;
  event.amount_scale = 100;
  return event;
}

void write_stream(const fs::path& directory) {
  md::SegmentJournalOptions options;
  options.directory = directory;
  options.segment_bytes = md::kMmapSegmentMinBytes;
  options.preload = true;
  md::SegmentJournalWriter writer(options, md::SegmentStreamKind::Normalized, 0, 0);
  CHECK_TRUE(writer.ok());

  auto quote = base_event(md::EventKind::Quote, 1001, 1, 1'000'000'000);
  quote.depth = 2;
  quote.bid_prices[0] = 1000;
  quote.bid_quantities[0] = 10;
  quote.bid_prices[1] = 999;
  quote.bid_quantities[1] = 20;
  quote.ask_prices[0] = 1001;
  quote.ask_quantities[0] = 5;
  quote.ask_prices[1] = 1002;
  quote.ask_quantities[1] = 7;
  CHECK_TRUE(writer.append_normalized(quote));

  auto delta = base_event(md::EventKind::OrderBookDelta, 1001, 1, 1'100'000'000);
  delta.side = md::Side::Buy;
  delta.update_action = md::UpdateAction::New;
  delta.order_price = 1000;
  delta.order_quantity = 15;
  CHECK_TRUE(writer.append_normalized(delta));

  auto trade = base_event(md::EventKind::Trade, 1001, 1, 1'200'000'000);
  trade.side = md::Side::Buy;
  trade.trade_price = 1001;
  trade.trade_quantity = 3;
  CHECK_TRUE(writer.append_normalized(trade));

  CHECK_TRUE(writer.flush());
}

void verify_state(const fs::path& state_directory) {
  const auto files = oms::list_state_files(state_directory, 1001);
  CHECK_TRUE(files.size() == 1);
  CHECK_TRUE(files[0].filename().string() == "state_0001_000003e9.bin");

  oms::MarketStateReader reader(files[0]);
  CHECK_TRUE(reader.ok());
  oms::MarketStateView view;
  std::string error;
  CHECK_TRUE(reader.read(view, &error));
  CHECK_TRUE(view.instrument_id == 1001);
  CHECK_TRUE(view.source_id == 1);
  CHECK_TRUE(view.book.bid_count == 2);
  CHECK_TRUE(view.book.ask_count == 2);
  CHECK_TRUE(view.book.bids[0].price == 1000);
  CHECK_TRUE(view.book.bids[0].quantity == 15);
  CHECK_TRUE(view.book.bids[1].price == 999);
  CHECK_TRUE(view.book.bids[1].quantity == 20);
  CHECK_TRUE(view.book.asks[0].price == 1001);
  CHECK_TRUE(view.book.asks[0].quantity == 5);
  CHECK_TRUE(view.book.asks[1].price == 1002);
  CHECK_TRUE(view.book.asks[1].quantity == 7);
  CHECK_TRUE(view.book.last_trade_price == 1001);
  CHECK_TRUE(view.book.last_trade_quantity == 3);
  CHECK_TRUE(view.kline_count >= 1);

  bool found_second = false;
  bool found_minute = false;
  for (std::size_t index = 0; index < view.kline_count; ++index) {
    const auto& bar = view.klines[index];
    if (bar.period_ns == 1'000'000'000LL) {
      found_second = true;
      CHECK_TRUE(bar.open == 1001);
      CHECK_TRUE(bar.high == 1001);
      CHECK_TRUE(bar.low == 1001);
      CHECK_TRUE(bar.close == 1001);
      CHECK_TRUE(bar.volume == 3);
      CHECK_TRUE(bar.trades == 1);
    }
    if (bar.period_ns == 60'000'000'000LL) found_minute = true;
  }
  CHECK_TRUE(found_second);
  CHECK_TRUE(found_minute);
}

}  // namespace

int main() {
  try {
    const auto root = fs::temp_directory_path() /
                      ("oms_market_data_" + std::to_string(::getpid()));
    const auto normalized = root / "norm";
    const auto state = root / "state";
    fs::remove_all(root);
    fs::create_directories(normalized);
    fs::create_directories(state);

    write_stream(normalized);

    oms::MarketDataOptions options;
    options.normalized_directory = normalized;
    options.state_directory = state;
    options.book_capacity = 4;
    options.instrument_capacity = 4;
    options.state_publish_interval_ns = 0;

    oms::MarketDataEngine engine(options);
    CHECK_TRUE(engine.ok());
    std::uint64_t events = 0;
    for (;;) {
      const auto result = engine.next();
      if (result.status == oms::MarketDataStatus::End) break;
      CHECK_TRUE(result.status == oms::MarketDataStatus::Ok);
      ++events;
    }
    CHECK_TRUE(events == 3);
    CHECK_TRUE(engine.consumed() == 3);
    engine.flush();
    CHECK_TRUE(engine.published() >= 1);

    verify_state(state);
    if (std::getenv("OMS_MARKET_KEEP") == nullptr) {
      fs::remove_all(root);
    } else {
      std::cout << "norm_dir=" << normalized << "\nstate_dir=" << state << "\n";
    }
    std::cout << "market_data_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "market_data_tests: FAIL: " << error.what() << '\n';
    return 1;
  }
}
