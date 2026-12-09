#include "oms/market_data.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Options {
  fs::path state_directory;
  std::uint32_t instrument{0};
  std::uint32_t source{0};
  bool source_set{false};
  bool json{false};
};

std::uint64_t parse_u64(const std::string& text) {
  std::size_t consumed = 0;
  const auto value = std::stoull(text, &consumed, 0);
  if (consumed != text.size()) throw std::runtime_error("invalid number: " + text);
  return value;
}

Options parse(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    auto next = [&]() -> std::string {
      if (index + 1 >= argc) throw std::runtime_error("missing value for " + argument);
      return argv[++index];
    };
    if (argument == "--state-dir") {
      options.state_directory = next();
    } else if (argument == "--instrument") {
      options.instrument = static_cast<std::uint32_t>(parse_u64(next()));
    } else if (argument == "--source") {
      options.source = static_cast<std::uint32_t>(parse_u64(next()));
      options.source_set = true;
    } else if (argument == "--json") {
      options.json = true;
    } else {
      throw std::runtime_error("unknown argument: " + argument);
    }
  }
  if (options.state_directory.empty() || options.instrument == 0) {
    throw std::runtime_error(
        "usage: oms_market_view --state-dir <dir> --instrument <id> [--source <id>] [--json]");
  }
  return options;
}

void print_json(const oms::MarketStateView& view) {
  std::cout << "{\"instrument\":" << view.instrument_id
            << ",\"source\":" << view.source_id
            << ",\"generation\":" << view.generation
            << ",\"local_seq\":" << view.local_sequence << ",\"book\":{"
            << "\"depth\":" << view.book.depth
            << ",\"crossed\":" << (view.book.crossed ? "true" : "false")
            << ",\"last_price\":" << view.book.last_trade_price
            << ",\"last_qty\":" << view.book.last_trade_quantity
            << ",\"bids\":[";
  for (std::size_t index = 0; index < view.book.bid_count; ++index) {
    if (index != 0) std::cout << ',';
    std::cout << '[' << view.book.bids[index].price << ','
              << view.book.bids[index].quantity << ']';
  }
  std::cout << "],\"asks\":[";
  for (std::size_t index = 0; index < view.book.ask_count; ++index) {
    if (index != 0) std::cout << ',';
    std::cout << '[' << view.book.asks[index].price << ','
              << view.book.asks[index].quantity << ']';
  }
  std::cout << "]},\"klines\":[";
  for (std::size_t index = 0; index < view.kline_count; ++index) {
    if (index != 0) std::cout << ',';
    const auto& bar = view.klines[index];
    std::cout << "{\"period_ns\":" << bar.period_ns
              << ",\"start_ns\":" << bar.start_ns << ",\"end_ns\":" << bar.end_ns
              << ",\"open\":" << bar.open << ",\"high\":" << bar.high
              << ",\"low\":" << bar.low << ",\"close\":" << bar.close
              << ",\"volume\":" << bar.volume << ",\"turnover\":" << bar.turnover
              << ",\"trades\":" << bar.trades << '}';
  }
  std::cout << "]}\n";
}

void print_text(const oms::MarketStateView& view) {
  std::cout << "instrument=" << view.instrument_id << " source=" << view.source_id
            << " local_seq=" << view.local_sequence
            << " generation=" << view.generation
            << " update_count=" << view.book.update_count
            << " crossed=" << (view.book.crossed ? "true" : "false") << '\n';
  std::cout << "ASKS\n";
  for (std::size_t index = view.book.ask_count; index > 0; --index) {
    const auto& level = view.book.asks[index - 1];
    std::cout << "  " << level.price << " x " << level.quantity << '\n';
  }
  std::cout << "BIDS\n";
  for (std::size_t index = 0; index < view.book.bid_count; ++index) {
    const auto& level = view.book.bids[index];
    std::cout << "  " << level.price << " x " << level.quantity << '\n';
  }
  std::cout << "KLINE\n";
  for (std::size_t index = 0; index < view.kline_count; ++index) {
    const auto& bar = view.klines[index];
    std::cout << "  period_ns=" << bar.period_ns << " [" << bar.start_ns << ','
              << bar.end_ns << ") O=" << bar.open << " H=" << bar.high
              << " L=" << bar.low << " C=" << bar.close << " V=" << bar.volume
              << " turnover=" << bar.turnover << " trades=" << bar.trades << '\n';
  }
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Options options = parse(argc, argv);
    const auto files = oms::list_state_files(options.state_directory, options.instrument);
    if (files.empty()) {
      std::cerr << "no state file for instrument " << options.instrument << " under "
                << options.state_directory << '\n';
      return 1;
    }
    bool printed = false;
    for (const auto& file : files) {
      oms::MarketStateReader reader(file);
      if (!reader.ok()) {
        std::cerr << file << ": " << reader.last_error() << '\n';
        continue;
      }
      oms::MarketStateView view;
      std::string error;
      if (!reader.read(view, &error)) {
        std::cerr << file << ": " << error << '\n';
        continue;
      }
      if (options.source_set && view.source_id != options.source) continue;
      if (options.json) print_json(view);
      else print_text(view);
      printed = true;
    }
    return printed ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "oms_market_view: " << error.what() << '\n';
    return 2;
  }
}
