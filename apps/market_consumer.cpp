#include "oms/market_data.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

volatile std::sig_atomic_t stop_requested = 0;

void handle_signal(int) { stop_requested = 1; }

struct Options {
  std::filesystem::path normalized_directory;
  std::filesystem::path state_directory;
  std::size_t book_capacity{256};
  std::uint64_t interval_ms{1};
  bool once{false};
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
    if (argument == "--norm-dir") {
      options.normalized_directory = next();
    } else if (argument == "--state-dir") {
      options.state_directory = next();
    } else if (argument == "--book-capacity") {
      options.book_capacity = static_cast<std::size_t>(parse_u64(next()));
    } else if (argument == "--interval-ms") {
      options.interval_ms = parse_u64(next());
    } else if (argument == "--once") {
      options.once = true;
    } else {
      throw std::runtime_error("unknown argument: " + argument);
    }
  }
  if (options.normalized_directory.empty() || options.state_directory.empty()) {
    throw std::runtime_error(
        "usage: oms_market_consumer --norm-dir <dir> --state-dir <dir> "
        "[--book-capacity N] [--interval-ms N] [--once]");
  }
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Options options = parse(argc, argv);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    oms::MarketDataOptions engine_options;
    engine_options.normalized_directory = options.normalized_directory;
    engine_options.state_directory = options.state_directory;
    engine_options.book_capacity = options.book_capacity;
    oms::MarketDataEngine engine(engine_options);
    if (!engine.ok()) {
      std::cerr << "market consumer: " << engine.last_error() << '\n';
      return 1;
    }

    std::uint64_t corrupt_events = 0;
    while (stop_requested == 0) {
      const auto result = engine.next();
      if (result.status == oms::MarketDataStatus::Ok) continue;
      if (result.status == oms::MarketDataStatus::End ||
          result.status == oms::MarketDataStatus::Incomplete) {
        if (options.once) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(options.interval_ms));
        continue;
      }
      ++corrupt_events;
      std::cerr << "market consumer: " << result.error << '\n';
      if (corrupt_events > 10) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(options.interval_ms));
    }
    engine.flush();
    std::cout << "{\"consumed\":" << engine.consumed()
              << ",\"rejected\":" << engine.rejected()
              << ",\"published\":" << engine.published()
              << ",\"corrupt\":" << corrupt_events << "}\n";
    return corrupt_events == 0 ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "oms_market_consumer: " << error.what() << '\n';
    return 2;
  }
}
