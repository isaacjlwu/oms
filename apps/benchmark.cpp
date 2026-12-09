#include "oms/oms.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

struct Percentiles {
  std::uint64_t p50;
  std::uint64_t p95;
  std::uint64_t p99;
  std::uint64_t p999;
};

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, double quantile) {
  const auto rank = static_cast<std::size_t>(std::ceil(quantile * static_cast<double>(sorted.size())));
  return sorted[std::min(sorted.size() - 1, rank == 0 ? 0 : rank - 1)];
}

Percentiles measure_percentiles(std::vector<std::uint64_t> samples) {
  std::sort(samples.begin(), samples.end());
  return {percentile(samples, 0.50), percentile(samples, 0.95), percentile(samples, 0.99),
          percentile(samples, 0.999)};
}

std::uint64_t median(std::vector<std::uint64_t> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

void print_round(std::string_view name, std::string_view mode, std::size_t round,
                 std::size_t count, const Percentiles& values) {
  std::cout << "{\"benchmark\":\"" << name << "\",\"mode\":\"" << mode << "\",\"round\":"
            << round << ",\"samples\":" << count << ",\"p50_ns\":" << values.p50
            << ",\"p95_ns\":" << values.p95 << ",\"p99_ns\":" << values.p99
            << ",\"p999_ns\":" << values.p999 << "}\n";
}

std::vector<Percentiles> run_risk(std::size_t rounds, std::size_t count) {
  oms::Instrument instrument{"IF.BENCH", 1, 1, 100, 1, 10000, 0};
  oms::RiskConfig config;
  config.max_order_quantity = 1000;
  config.max_order_notional = 1000000;
  oms::RiskEngine risk({{instrument.id, instrument}}, config);
  oms::OmsState state;
  state.account.cash = std::numeric_limits<oms::Money>::max();
  state.account.positions[instrument.id].long_yesterday.quantity = 2000;
  oms::NewOrderCommand command{"risk-command", "risk-order", instrument.id,
                               oms::Side::Buy, 100, 1, 1000};
  command.account_id = "account";
  command.strategy_id = "strategy";
  const std::string key = oms::scope_key(command.account_id, instrument.id);
  for (std::size_t index = 0; index < 1000; ++index) {
    oms::NewOrderCommand resting_command = command;
    resting_command.command_id = "resting-command-" + std::to_string(index);
    resting_command.order_id = "resting-order-" + std::to_string(index);
    resting_command.side = oms::Side::Sell;
    resting_command.price = 101 + static_cast<oms::Price>(index % 100);
    resting_command.offset = oms::Offset::CloseYesterday;
    oms::Order resting;
    resting.command = resting_command;
    resting.status = oms::OrderStatus::Accepted;
    state.orders.emplace(resting_command.order_id, resting);
    state.active_orders[key].insert(resting_command.order_id);
    ++state.active_prices[key].sell_limits[resting_command.price];
    ++state.exposure[key].active_sell;
    ++state.exposure[key].pending_close_long;
  }
  std::vector<Percentiles> results;
  for (std::size_t round = 0; round < rounds; ++round) {
    std::vector<std::uint64_t> samples;
    samples.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      const auto start = std::chrono::steady_clock::now();
      const auto decision = risk.check_new(command, state);
      const auto end = std::chrono::steady_clock::now();
      if (!decision.ok()) {
        std::abort();
      }
      samples.push_back(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()));
    }
    results.push_back(measure_percentiles(std::move(samples)));
    print_round("risk", "stp-index", round, count, results.back());
  }
  return results;
}

std::vector<Percentiles> run_gateway(oms::JournalMode mode, std::size_t rounds,
                                     std::size_t count) {
  std::vector<Percentiles> results;
  const std::string mode_name = mode == oms::JournalMode::Memory
                                    ? "Memory"
                                    : mode == oms::JournalMode::Buffered ? "Buffered" : "Sync";
  for (std::size_t round = 0; round < rounds; ++round) {
    const auto directory = std::filesystem::temp_directory_path() /
                           ("oms-bench-" + mode_name + "-" + std::to_string(round) + "-" +
                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    std::unique_ptr<oms::Journal> journal;
    if (mode == oms::JournalMode::Memory) {
      journal = std::make_unique<oms::MemoryJournal>();
    } else {
      journal = std::make_unique<oms::FileJournal>(directory / "orders.bin", mode, 64);
    }
    oms::Instrument instrument{"IF.BENCH", 1, 1, 100, 1, 10000, 0};
    oms::RiskConfig config;
    config.max_order_notional = 1000000;
    oms::Account account;
    account.cash = std::numeric_limits<oms::Money>::max();
    oms::SimulatedGateway gateway(99);
    oms::Oms oms(oms::RiskEngine({{instrument.id, instrument}}, config), gateway, account,
                 std::move(journal));
    gateway.connect();
    oms.drain_reports();
    std::vector<std::uint64_t> samples;
    samples.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      const std::string suffix = std::to_string(index);
      const oms::NewOrderCommand command{"c" + suffix, "o" + suffix, instrument.id,
                                         oms::Side::Buy, 1, 1, static_cast<oms::TimeNs>(index)};
      const auto start = std::chrono::steady_clock::now();
      const auto result = oms.submit(command);
      oms.drain_reports();
      const auto end = std::chrono::steady_clock::now();
      if (!result.ok() || oms.find_order(command.order_id)->status != oms::OrderStatus::Accepted) {
        std::abort();
      }
      samples.push_back(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()));
    }
    oms.flush();
    results.push_back(measure_percentiles(std::move(samples)));
    print_round("command_to_accept", mode_name, round, count, results.back());
    std::filesystem::remove_all(directory);
  }
  return results;
}

void print_summary(std::string_view name, std::string_view mode,
                   const std::vector<Percentiles>& rounds, std::uint64_t target_p99,
                   std::uint64_t target_p999) {
  std::vector<std::uint64_t> p99;
  std::vector<std::uint64_t> p999;
  for (const auto& round : rounds) {
    p99.push_back(round.p99);
    p999.push_back(round.p999);
  }
  const auto median_p99 = median(p99);
  const auto median_p999 = median(p999);
  std::cout << "{\"summary\":\"" << name << "\",\"mode\":\"" << mode
            << "\",\"median_p99_ns\":" << median_p99 << ",\"median_p999_ns\":" << median_p999
            << ",\"target_p99_ns\":" << target_p99 << ",\"target_p999_ns\":" << target_p999
            << ",\"target_met\":";
  if (target_p99 == 0 && target_p999 == 0) {
    std::cout << "null";
  } else {
    std::cout << (median_p99 <= target_p99 && median_p999 <= target_p999 ? "true" : "false");
  }
  std::cout << "}\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t rounds = 5;
  std::size_t scale = 1;
  if (argc > 1) {
    rounds = std::stoull(argv[1]);
  }
  if (argc > 2) {
    scale = std::stoull(argv[2]);
  }
  if (rounds == 0 || scale == 0) {
    std::cerr << "usage: oms_benchmark [rounds>0] [scale>0]\n";
    return 2;
  }
  const auto risk = run_risk(rounds, 100000 * scale);
  print_summary("risk", "stp-index", risk, 5000, 20000);
  const auto memory = run_gateway(oms::JournalMode::Memory, rounds, 20000 * scale);
  print_summary("command_to_accept", "Memory", memory, 50000, 200000);
  const auto buffered = run_gateway(oms::JournalMode::Buffered, rounds, 20000 * scale);
  print_summary("command_to_accept", "Buffered", buffered, 0, 0);
  const auto sync = run_gateway(oms::JournalMode::Sync, rounds, 1000 * scale);
  print_summary("command_to_accept", "Sync", sync, 0, 0);
  return 0;
}
