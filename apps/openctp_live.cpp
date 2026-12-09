#include "oms/oms.h"
#include "oms/openctp_gateway.h"

#include "market/wt_live.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpessimizing-move"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "WTSVariant.hpp"
#pragma GCC diagnostic pop

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view kAuthorizedInstrument = "rb2705";
constexpr std::string_view kAuthorizedExchange = "SHFE";
constexpr oms::TimeNs kMarketMaxAgeNs = 5000000000LL;

oms::TimeNs now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string json_escape(std::string_view value) {
  std::string result;
  for (const char character : value) {
    switch (character) {
      case '"': result += "\\\""; break;
      case '\\': result += "\\\\"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (static_cast<unsigned char>(character) < 0x20) {
          result += '?';
        } else {
          result += character;
        }
    }
  }
  return result;
}

std::string trim(std::string value) {
  const auto first = value.find_first_not_of(" \t\r");
  if (first == std::string::npos) {
    return {};
  }
  const auto last = value.find_last_not_of(" \t\r");
  return value.substr(first, last - first + 1);
}

std::map<std::string, std::string, std::less<>> read_config(const std::string& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("unable to open config");
  }
  std::map<std::string, std::string, std::less<>> values;
  std::string line;
  while (std::getline(input, line)) {
    line = trim(std::move(line));
    if (line.empty() || line.front() == '#' || line.front() == ';' || line.front() == '[') {
      continue;
    }
    const auto separator = line.find('=');
    if (separator == std::string::npos) {
      throw std::runtime_error("invalid config line");
    }
    values[trim(line.substr(0, separator))] = trim(line.substr(separator + 1));
  }
  return values;
}

std::string required(const std::map<std::string, std::string, std::less<>>& values,
                     const std::string& key) {
  const auto found = values.find(key);
  if (found == values.end() || found->second.empty()) {
    throw std::runtime_error("missing required config: " + key);
  }
  return found->second;
}

std::string optional(const std::map<std::string, std::string, std::less<>>& values,
                     const std::string& key) {
  const auto found = values.find(key);
  return found == values.end() ? std::string{} : found->second;
}

template <typename T>
T number(const std::string& text, const char* name) {
  T value{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
    throw std::runtime_error(std::string("invalid numeric option: ") + name);
  }
  return value;
}

struct Options {
  std::string config_path;
  std::string market_config_path;
  std::string flow_override;
  std::string instrument;
  std::string exchange;
  bool cancel_old{false};
  bool order{false};
};

Options parse_options(int argc, char** argv) {
  if (argc < 2) {
    throw std::runtime_error("config path is required");
  }
  Options options;
  options.config_path = argv[1];
  for (int index = 2; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    const auto next = [&]() -> std::string {
      if (index + 1 >= argc) {
        throw std::runtime_error("missing option value");
      }
      return argv[++index];
    };
    if (argument == "--cancel-old") {
      options.cancel_old = true;
    } else if (argument == "--order") {
      options.order = true;
    } else if (argument == "--flow") {
      options.flow_override = next();
    } else if (argument == "--market-config") {
      options.market_config_path = next();
    } else if (argument == "--instrument") {
      options.instrument = next();
    } else if (argument == "--exchange") {
      options.exchange = next();
    } else {
      throw std::runtime_error("unknown option");
    }
  }
  if (options.cancel_old && options.order) {
    throw std::runtime_error("--cancel-old and --order are mutually exclusive");
  }
  return options;
}

void require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::filesystem::path absolute_from(const std::filesystem::path& base,
                                    const std::string& value) {
  const std::filesystem::path path(value);
  return std::filesystem::absolute(path.is_relative() ? base / path : path);
}

struct VariantHolder {
  VariantHolder() : value(wtp::WTSVariant::createObject()) {
    if (value == nullptr) {
      throw std::runtime_error("unable to create market parser config");
    }
  }
  ~VariantHolder() {
    if (value != nullptr) {
      value->release();
    }
  }
  VariantHolder(const VariantHolder&) = delete;
  VariantHolder& operator=(const VariantHolder&) = delete;
  wtp::WTSVariant* value;
};

oms::BrokerSnapshot local_snapshot(const oms::BrokerSnapshot& source, const oms::Oms& oms) {
  oms::BrokerSnapshot result = source;
  result.orders.clear();
  result.trades.clear();
  std::set<std::string, std::less<>> retained;
  for (const oms::BrokerOrder& order : source.orders) {
    if (oms.find_order(order.intent.order_id) != nullptr || oms::active(order.status)) {
      retained.insert(order.intent.order_id);
      result.orders.push_back(order);
    }
  }
  for (const oms::Trade& trade : source.trades) {
    if (retained.contains(trade.order_id)) {
      result.trades.push_back(trade);
    }
  }
  return result;
}

std::vector<oms::BrokerOrder> active_orders(const oms::BrokerSnapshot& snapshot) {
  std::vector<oms::BrokerOrder> result;
  std::copy_if(snapshot.orders.begin(), snapshot.orders.end(), std::back_inserter(result),
               [](const oms::BrokerOrder& order) { return oms::active(order.status); });
  return result;
}

bool authorized_target(const oms::BrokerOrder& order) {
  return order.intent.instrument_id == kAuthorizedInstrument &&
         order.intent.binding.exchange_id == kAuthorizedExchange && order.intent.side == oms::Side::Buy &&
         order.intent.offset == oms::Offset::Open && order.intent.quantity == 1 &&
         order.cumulative_quantity == 0 && order.leaves_quantity == 1;
}

bool fresh_market(const oms::MarketSnapshot* market, oms::TimeNs observed) {
  return market != nullptr && market->receive_time_ns > 0 && market->receive_time_ns <= observed &&
         observed - market->receive_time_ns <= kMarketMaxAgeNs && market->last_price > 0 &&
         market->bid_price > 0 && market->ask_price >= market->bid_price;
}

class MarketInput {
 public:
  MarketInput(oms::Oms& oms, std::string instrument, const oms::Instrument& contract,
              const std::map<std::string, std::string, std::less<>>& config,
              const std::filesystem::path& flow_path)
      : oms_(oms), instrument_(std::move(instrument)) {
    require(contract.volume_multiple > 0 &&
                static_cast<std::uint64_t>(contract.volume_multiple) <=
                    std::numeric_limits<std::uint32_t>::max(),
            "invalid market volume multiple");
    md::WtLiveInstrument market_instrument;
    market_instrument.exchange = required(config, "exchange_id");
    market_instrument.symbol = instrument_;
    market_instrument.product = instrument_;
    market_instrument.price_scale = 1;
    market_instrument.quantity_scale = 1;
    market_instrument.price_tick = static_cast<double>(contract.tick_size);
    market_instrument.volume_multiple = static_cast<std::uint32_t>(contract.volume_multiple);
    options_.protocol = md::Protocol::OpenCtp;
    options_.queue_capacity = 1024;
    options_.instruments.push_back(std::move(market_instrument));

    parser_.value->append("type", "openctp");
    parser_.value->append("ctpmodule", OMS_OPENCTP_TTS_MD_MODULE);
    parser_.value->append("front", required(config, "front_address").c_str());
    parser_.value->append("broker", required(config, "broker_id").c_str());
    parser_.value->append("user", required(config, "user_id").c_str());
    parser_.value->append("pass", required(config, "password").c_str());
    const auto market_flow = flow_path / "market";
    std::filesystem::create_directories(market_flow);
    parser_.value->append("flowdir", market_flow.string().c_str());
    adapter_ = std::make_unique<md::WtLiveAdapter>(
        options_, [this](const md::MarketEvent& event) { on_event(event); });
  }

  bool start() {
    require(adapter_->init(*parser_.value), "market parser initialization failed");
    require(adapter_->start(), "market parser start failed");
    wtp::CodeSet codes;
    codes.insert(required_exchange() + "." + instrument_);
    require(adapter_->subscribe(codes), "market subscription failed");
    return adapter_->connect();
  }

  void stop() { adapter_->stop(); }

  bool wait_until_fresh(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline && adapter_->connected()) {
      oms_.drain_reports();
      oms_.drain_markets();
      const auto found = oms_.state().markets.find(instrument_);
      if (found != oms_.state().markets.end() &&
          fresh_market(&found->second, now_ns())) {
        return true;
      }
      if (conversion_failures_.load() != 0 || adapter_->stats().rejected != 0 ||
          adapter_->stats().backpressure_failures != 0) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  }

  const oms::MarketSnapshot* current() {
    oms_.drain_reports();
    oms_.drain_markets();
    const auto found = oms_.state().markets.find(instrument_);
    return found == oms_.state().markets.end() ? nullptr : &found->second;
  }

  md::WtLiveStats stats() const { return adapter_->stats(); }
  std::uint64_t conversion_failures() const { return conversion_failures_.load(); }

 private:
  std::string required_exchange() const {
    return options_.instruments.front().exchange;
  }

  void on_event(const md::MarketEvent& event) {
    if (event.kind != md::EventKind::Quote || event.protocol != md::Protocol::OpenCtp ||
        event.instrument_id != 1 || event.price_scale != 1 || event.quantity_scale != 1) {
      ++conversion_failures_;
      return;
    }
    oms::MarketSnapshot market;
    market.instrument_id = instrument_;
    market.last_price = event.last_price;
    market.bid_price = event.bid_prices.front();
    market.ask_price = event.ask_prices.front();
    market.bid_quantity = event.bid_quantities.front();
    market.ask_quantity = event.ask_quantities.front();
    market.upper_limit = event.upper_limit_price;
    market.lower_limit = event.lower_limit_price;
    market.exchange_time_ns = event.exchange_time_ns;
    market.receive_time_ns = event.receive_time_ns;
    market.sequence = ++sequence_;
    market.replay = true;
    if (!oms_.enqueue_market(market)) {
      ++conversion_failures_;
    }
  }

  oms::Oms& oms_;
  std::string instrument_;
  md::WtLiveOptions options_;
  VariantHolder parser_;
  std::unique_ptr<md::WtLiveAdapter> adapter_;
  std::atomic<std::int64_t> sequence_{0};
  std::atomic<std::uint64_t> conversion_failures_{0};
};

oms::RiskConfig live_risk_config(const std::string& account_id, const std::string& instrument_id) {
  oms::RiskConfig config;
  config.max_order_quantity = 1;
  config.max_order_notional = 1000000;
  config.max_orders_per_window = 1;
  config.rate_window_ns = 60000000000LL;
  config.require_complete_limits = true;
  config.require_market = true;
  config.allow_replay_market = true;
  config.market_max_age_ns = kMarketMaxAgeNs;
  oms::RiskLimit limit;
  limit.max_order_quantity = 1;
  limit.max_order_notional = 1000000;
  limit.max_daily_turnover = 1000000;
  config.owner_limits.emplace("openctp-live-owner", limit);
  config.account_limits.emplace(account_id, limit);
  config.strategy_limits.emplace("openctp-live-once", limit);
  config.instrument_limits.emplace(instrument_id, limit);
  return config;
}

bool wait_terminal(oms::Oms& oms, const oms::OpenCtpGateway& gateway,
                   const std::string& order_id, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline && gateway.connected()) {
    oms.drain_reports();
    const auto* order = oms.find_order(order_id);
    if (order != nullptr && oms::terminal(order->status)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  oms.drain_reports();
  const auto* order = oms.find_order(order_id);
  return order != nullptr && oms::terminal(order->status);
}

const oms::BrokerOrder* broker_order(const oms::BrokerSnapshot& snapshot,
                                     const std::string& order_id) {
  const auto found = std::find_if(snapshot.orders.begin(), snapshot.orders.end(),
                                  [&](const oms::BrokerOrder& order) {
                                    return order.intent.order_id == order_id;
                                  });
  return found == snapshot.orders.end() ? nullptr : &*found;
}

void print_market(const oms::MarketSnapshot* market) {
  if (market == nullptr) {
    std::cout << "null";
    return;
  }
  std::cout << "{\"last\":" << market->last_price << ",\"bid\":" << market->bid_price
            << ",\"ask\":" << market->ask_price << ",\"bid_quantity\":" << market->bid_quantity
            << ",\"ask_quantity\":" << market->ask_quantity
            << ",\"receive_time_ns\":" << market->receive_time_ns
            << ",\"sequence\":" << market->sequence << ",\"replay\":" << market->replay << '}';
}

int run(const Options& options) {
  std::cout << std::boolalpha;
  const auto values = read_config(options.config_path);
  oms::OpenCtpConfig config;
  config.front_address = required(values, "front_address");
  config.broker_id = required(values, "broker_id");
  config.user_id = required(values, "user_id");
  config.password = required(values, "password");
  config.app_id = optional(values, "app_id");
  config.auth_code = optional(values, "auth_code");
  config.exchange_id = options.exchange.empty() ? required(values, "exchange_id") : options.exchange;
  config.instrument_id = options.instrument.empty()
                             ? optional(values, "instrument_id").empty()
                                   ? required(values, "instrument.1")
                                   : optional(values, "instrument_id")
                             : options.instrument;
  config.price_tick = 1;
  config.price_type = oms::OpenCtpPriceType::Limit;
  if (const std::string timeout = optional(values, "timeout_ms"); !timeout.empty()) {
    config.timeout_ms = number<int>(timeout, "timeout_ms");
  }
  if (options.cancel_old || options.order) {
    require(config.instrument_id == kAuthorizedInstrument &&
                config.exchange_id == kAuthorizedExchange,
            "online mutation is restricted to SHFE rb2705");
  }

  const auto config_directory = std::filesystem::path(options.config_path).parent_path();
  config.flow_path = absolute_from(config_directory,
                                   options.flow_override.empty() ? required(values, "flow_path")
                                                                 : options.flow_override)
                         .string();
  std::filesystem::create_directories(config.flow_path);
  const auto journal_path = std::filesystem::path(config.flow_path) /
                            ("oms-" + std::to_string(now_ns()) + ".bin");

  oms::OpenCtpGateway gateway(config);
  require(gateway.connect(), "OpenCTP trader connect failed");
  const oms::BrokerSnapshot initial = gateway.query_snapshot();
  if (!initial.complete() || !initial.error.empty()) {
    throw std::runtime_error("complete broker snapshot is required: " + initial.error);
  }
  const auto contract = std::find_if(initial.instruments.begin(), initial.instruments.end(),
                                     [&](const oms::Instrument& instrument) {
                                       return instrument.id == config.instrument_id;
                                     });
  require(contract != initial.instruments.end(), "target instrument snapshot is missing");

  std::map<std::string, oms::Instrument, std::less<>> instruments;
  for (oms::Instrument instrument : initial.instruments) {
    if (instrument.id == config.instrument_id) {
      instrument.require_market = true;
      instrument.market_max_age_ns = kMarketMaxAgeNs;
      instrument.max_deviation_ticks = 20;
    }
    instruments.emplace(instrument.id, std::move(instrument));
  }
  auto oms_deleter = [&gateway](oms::Oms* value) {
    gateway.set_report_handler({});
    delete value;
  };
  std::unique_ptr<oms::Oms, decltype(oms_deleter)> oms(
      new oms::Oms(oms::RiskEngine(std::move(instruments),
                                  live_risk_config(config.user_id, config.instrument_id)),
                   gateway, initial.account,
                   std::make_unique<oms::FileJournal>(journal_path, oms::JournalMode::Sync)),
      oms_deleter);
  const oms::Result initial_applied = oms->apply_snapshot(local_snapshot(initial, *oms));
  const std::vector<oms::BrokerOrder> initial_active = active_orders(initial);

  const auto market_values = read_config(options.market_config_path.empty()
                                             ? required(values, "market_config")
                                             : options.market_config_path);
  oms::Instrument market_contract = *contract;
  const std::string market_exchange = optional(market_values, "exchange_id").empty()
                                          ? config.exchange_id
                                          : market_values.at("exchange_id");
  auto market_config = market_values;
  market_config["exchange_id"] = market_exchange;
  MarketInput market(*oms, config.instrument_id, market_contract, market_config,
                     std::filesystem::path(config.flow_path));
  require(market.start(), "OpenCTP market connect failed");
  require(market.wait_until_fresh(config.timeout_ms), "fresh valid market data is required");

  if (!options.cancel_old && !options.order) {
    const auto stats = market.stats();
    const auto* current = market.current();
    const bool ok = current != nullptr && gateway.connected() && initial_applied.ok() &&
                    oms->state().reconcile_required.empty() && !oms->state().kill_switch.global &&
                    stats.backpressure_failures == 0 && market.conversion_failures() == 0;
    const auto position = initial.account.positions.find(config.instrument_id);
    const oms::Quantity long_position =
        position == initial.account.positions.end() ? 0 : position->second.long_quantity();
    const oms::Quantity short_position =
        position == initial.account.positions.end() ? 0 : position->second.short_quantity();
    std::cout << "{\"ok\":" << ok << ",\"mode\":\"read-only\",\"snapshot_complete\":true"
              << ",\"snapshot_generation\":" << initial.generation
              << ",\"account_cash\":" << oms->state().account.cash
              << ",\"position\":{\"long\":" << long_position << ",\"short\":" << short_position
              << "},\"active_orders\":" << initial_active.size()
              << ",\"reconcile_required\":" << oms->state().reconcile_required.size()
              << ",\"snapshot_apply_code\":" << static_cast<int>(initial_applied.code)
              << ",\"target_fills\":[";
    bool first_fill = true;
    for (const auto& trade : initial.trades) {
      if (trade.instrument_id != config.instrument_id || trade.side != oms::Side::Buy ||
          trade.offset != oms::Offset::Open) {
        continue;
      }
      const auto fill_order =
          std::find_if(initial.orders.begin(), initial.orders.end(), [&](const oms::BrokerOrder& order) {
            return order.intent.order_id == trade.order_id;
          });
      if (!first_fill) {
        std::cout << ',';
      }
      first_fill = false;
      std::cout << "{\"trade_id\":\"" << json_escape(trade.trade_id) << "\",\"quantity\":"
                << trade.quantity << ",\"price\":" << trade.price << ",\"order_status\":\""
                << (fill_order == initial.orders.end() ? "Missing"
                                                       : oms::to_string(fill_order->status))
                << "\",\"order_quantity\":"
                << (fill_order == initial.orders.end() ? 0 : fill_order->intent.quantity)
                << ",\"order_cumulative\":"
                << (fill_order == initial.orders.end() ? 0 : fill_order->cumulative_quantity) << '}';
    }
    std::cout << "],\"market\":";
    print_market(current);
    std::cout << ",\"market_stats\":{\"delivered\":" << stats.delivered
              << ",\"rejected\":" << stats.rejected << ",\"backpressure\":"
              << stats.backpressure_failures << "},\"external_orders\":0,\"external_cancels\":0}\n";
    market.stop();
    gateway.disconnect();
    oms->drain_reports();
    oms->flush();
    return ok ? 0 : 1;
  }

  if (options.cancel_old) {
    require(initial_active.size() == 1 && authorized_target(initial_active.front()),
            "exactly one unfilled rb2705 buy-open active order is required");
    const oms::BrokerOrder adopted = initial_active.front();
    require(oms->adopt_order(adopted).ok(), "old order adoption failed");
    const std::string unique = std::to_string(now_ns());
    const auto cancel = oms->submit(
        oms::CancelOrderCommand{"openctp-cancel-old-" + unique, adopted.intent.order_id, now_ns()});
    require(cancel.ok(), "old order cancel was not submitted");
    require(gateway.external_cancel_count() == 1 && gateway.external_new_count() == 0,
            "old order cancel count is not exactly one");
    (void)wait_terminal(*oms, gateway, adopted.intent.order_id, config.timeout_ms);
    const oms::BrokerSnapshot final = gateway.query_snapshot();
    oms->drain_reports();
    const oms::Result final_applied = oms->apply_snapshot(local_snapshot(final, *oms));
    const auto* local = oms->find_order(adopted.intent.order_id);
    const auto* external = broker_order(final, adopted.intent.order_id);
    const bool ok = final.complete() && final_applied.ok() && local != nullptr && external != nullptr &&
                    local->status == oms::OrderStatus::Canceled &&
                    external->status == oms::OrderStatus::Canceled && external->cumulative_quantity == 0 &&
                    gateway.external_cancel_count() == 1 && gateway.external_new_count() == 0;
    std::cout << "{\"ok\":" << ok << ",\"mode\":\"cancel-old\",\"status\":\""
              << (local == nullptr ? "Missing" : oms::to_string(local->status))
              << "\",\"broker_status\":\""
              << (external == nullptr ? "Missing" : oms::to_string(external->status))
              << "\",\"order_ref\":\"" << json_escape(local == nullptr ? "" : local->binding.order_ref)
              << "\",\"order_sys_id\":\""
              << json_escape(local == nullptr ? "" : local->binding.order_sys_id)
              << "\",\"snapshot_complete\":" << final.complete()
              << ",\"snapshot_apply_code\":" << static_cast<int>(final_applied.code)
              << ",\"external_orders\":" << gateway.external_new_count()
              << ",\"external_cancels\":" << gateway.external_cancel_count()
              << ",\"gateway_error\":\"" << json_escape(gateway.last_error()) << "\"}\n";
    market.stop();
    gateway.disconnect();
    oms->drain_reports();
    oms->flush();
    return ok ? 0 : 1;
  }

  require(initial_active.empty() && initial_applied.ok() &&
              oms->state().reconcile_required.empty() && !oms->state().kill_switch.global,
          "new order requires a clean, fully reconciled book");
  const oms::MarketSnapshot* observed = market.current();
  require(fresh_market(observed, now_ns()) && observed->ask_price > 0 && observed->ask_quantity >= 1,
          "a fresh nonempty ask is required immediately before ordering");
  const oms::Price order_price = observed->ask_price;
  const oms::TimeNs started = now_ns();
  const std::string unique = std::to_string(started);
  const std::string order_id = "openctp-ioc-" + unique;
  const oms::NewOrderCommand command{"openctp-command-" + unique,
                                     order_id,
                                     config.instrument_id,
                                     oms::Side::Buy,
                                     order_price,
                                     1,
                                     started,
                                     "openctp-live-owner",
                                     config.user_id,
                                     "openctp-live-once",
                                     oms::Offset::Open,
                                     oms::TimeInForce::IOC,
                                     oms::OrderPriceType::Limit,
                                     config.instrument_id};
  const auto submitted = oms->submit(command);
  require(submitted.ok(), "the unique IOC order was rejected before submission");
  require(gateway.external_new_count() == 1 && gateway.external_cancel_count() == 0,
          "new order count is not exactly one");
  (void)wait_terminal(*oms, gateway, order_id, config.timeout_ms);
  const oms::BrokerSnapshot final = gateway.query_snapshot();
  oms->drain_reports();
  oms->drain_markets();
  const oms::Result final_applied = oms->apply_snapshot(local_snapshot(final, *oms));
  const auto* local = oms->find_order(order_id);
  const auto* external = broker_order(final, order_id);
  std::vector<oms::Trade> broker_trades;
  std::copy_if(final.trades.begin(), final.trades.end(), std::back_inserter(broker_trades),
               [&](const oms::Trade& trade) { return trade.order_id == order_id; });
  std::vector<oms::Trade> local_trades;
  std::copy_if(oms->state().trades.begin(), oms->state().trades.end(),
               std::back_inserter(local_trades),
               [&](const oms::Trade& trade) { return trade.order_id == order_id; });

  const auto before_position = initial.account.positions.find(config.instrument_id);
  const auto after_position = oms->state().account.positions.find(config.instrument_id);
  const oms::Quantity before_long = before_position == initial.account.positions.end()
                                        ? 0
                                        : before_position->second.long_quantity();
  const oms::Quantity before_short = before_position == initial.account.positions.end()
                                         ? 0
                                         : before_position->second.short_quantity();
  const oms::Quantity after_long = after_position == oms->state().account.positions.end()
                                       ? 0
                                       : after_position->second.long_quantity();
  const oms::Quantity after_short = after_position == oms->state().account.positions.end()
                                        ? 0
                                        : after_position->second.short_quantity();
  const bool trade_proof = broker_trades.size() == 1 && local_trades.size() == 1 &&
                           broker_trades.front().quantity == 1 && local_trades.front().quantity == 1 &&
                           !broker_trades.front().trade_id.empty() &&
                           broker_trades.front().trade_id == local_trades.front().trade_id;
  const bool position_proof = after_long == before_long + 1 && after_short == before_short;
  const bool funds_proof = oms->state().account.cash >= 0 &&
                           oms->state().account.cash <= initial.account.cash;
  const bool ok = final.complete() && final_applied.ok() && local != nullptr && external != nullptr &&
                  local->status == oms::OrderStatus::Filled && external->status == oms::OrderStatus::Filled &&
                  local->cumulative_quantity == 1 && external->cumulative_quantity == 1 &&
                  external->leaves_quantity == 0 && trade_proof && position_proof && funds_proof &&
                  gateway.external_new_count() == 1 && gateway.external_cancel_count() == 0;
  const oms::TimeNs callback = gateway.first_order_callback_ns(order_id);
  std::cout << "{\"ok\":" << ok << ",\"mode\":\"ioc-order\",\"status\":\""
            << (local == nullptr ? "Missing" : oms::to_string(local->status))
            << "\",\"broker_status\":\""
            << (external == nullptr ? "Missing" : oms::to_string(external->status))
            << "\",\"time_in_force\":\"IOC\",\"order_price\":" << order_price
            << ",\"order_ref\":\"" << json_escape(local == nullptr ? "" : local->binding.order_ref)
            << "\",\"order_sys_id\":\""
            << json_escape(local == nullptr ? "" : local->binding.order_sys_id)
            << "\",\"trade_id\":\""
            << json_escape(local_trades.empty() ? "" : local_trades.front().trade_id)
            << "\",\"trade_count\":" << local_trades.size()
            << ",\"position\":{\"long_before\":" << before_long << ",\"long_after\":" << after_long
            << ",\"short_before\":" << before_short << ",\"short_after\":" << after_short
            << "},\"funds\":{\"available_before\":" << initial.account.cash
            << ",\"available_after\":" << oms->state().account.cash
            << "},\"snapshot_complete\":" << final.complete()
            << ",\"snapshot_apply_code\":" << static_cast<int>(final_applied.code)
            << ",\"external_orders\":" << gateway.external_new_count()
            << ",\"external_cancels\":" << gateway.external_cancel_count()
            << ",\"submit_to_callback_ns\":";
  if (callback >= started && callback > 0) {
    std::cout << callback - started;
  } else {
    std::cout << "null";
  }
  std::cout << ",\"gateway_error\":\"" << json_escape(gateway.last_error()) << "\"}\n";
  market.stop();
  gateway.disconnect();
  oms->drain_reports();
  oms->flush();
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(parse_options(argc, argv));
  } catch (const std::exception& error) {
    std::cout << std::boolalpha << "{\"ok\":false,\"stage\":\"local\",\"error\":\""
              << json_escape(error.what()) << "\"}\n";
    return 2;
  }
}
