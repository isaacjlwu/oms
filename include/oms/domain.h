#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace oms {

using Price = std::int64_t;
using Quantity = std::int64_t;
using Money = std::int64_t;
using TimeNs = std::int64_t;

enum class Side : std::uint8_t { Buy = 1, Sell = 2 };
enum class Offset : std::uint8_t { Open = 1, Close = 2, CloseToday = 3, CloseYesterday = 4 };
enum class TimeInForce : std::uint8_t { GFD = 1, IOC = 2 };
enum class OrderPriceType : std::uint8_t { Limit = 1, Counterparty = 2 };

enum class OrderStatus : std::uint8_t {
  PendingNew = 1,
  Accepted = 2,
  PartiallyFilled = 3,
  Filled = 4,
  PendingCancel = 5,
  Canceled = 6,
  Rejected = 7,
};

bool terminal(OrderStatus status);
bool active(OrderStatus status);
const char* to_string(OrderStatus status);

enum class ReportType : std::uint8_t {
  Accepted = 1,
  Rejected = 2,
  Trade = 3,
  CancelAccepted = 4,
  Canceled = 5,
  CancelRejected = 6,
  SessionConnected = 7,
  SessionDisconnected = 8,
  ReconcileRequired = 9,
};

enum class RiskReason : std::uint8_t {
  None = 0,
  InvalidField = 1,
  UnknownInstrument = 2,
  InvalidTick = 3,
  InvalidLot = 4,
  PriceBand = 5,
  PriceDeviation = 6,
  QuantityLimit = 7,
  NotionalLimit = 8,
  OrderRate = 9,
  InsufficientCash = 10,
  InsufficientPosition = 11,
  NumericOverflow = 12,
  PositionLimit = 13,
  DailyTurnoverLimit = 14,
  SelfTrade = 15,
  KillSwitch = 16,
  StaleMarket = 17,
  MissingMarket = 18,
  CancelRate = 19,
  RejectRate = 20,
  SnapshotIncomplete = 21,
  Configuration = 22,
  PositionBucket = 23,
  ReplayMarket = 24,
  DailyLossLimit = 25,
  MarginUtilization = 26,
  PortfolioGross = 27,
  PortfolioNet = 28,
};

const char* to_string(RiskReason reason);

enum class ErrorCode : std::uint8_t {
  Ok = 0,
  CommandConflict = 1,
  ReportConflict = 2,
  UnknownOrder = 3,
  InvalidState = 4,
  RiskRejected = 5,
  InvalidReport = 6,
  JournalError = 7,
  GatewayUnavailable = 8,
  QueueFull = 9,
  SnapshotConflict = 10,
  MarketError = 11,
};

struct Result {
  ErrorCode code{ErrorCode::Ok};
  RiskReason risk{RiskReason::None};
  bool duplicate{false};
  std::string detail{};

  bool ok() const { return code == ErrorCode::Ok; }
  bool operator==(const Result&) const = default;
};

struct Instrument {
  std::string id;
  Price tick_size{1};
  Quantity lot_size{1};
  Price reference_price{0};
  Price lower_limit{1};
  Price upper_limit{0};
  std::int64_t max_deviation_ticks{0};
  Quantity volume_multiple{1};
  std::int64_t long_margin_rate{0};
  std::int64_t short_margin_rate{0};
  std::int64_t margin_rate_scale{1000000};
  Money open_fee{0};
  Money close_fee{0};
  Money close_today_fee{0};
  Money close_yesterday_fee{0};
  std::int64_t open_fee_rate{0};
  std::int64_t close_fee_rate{0};
  std::int64_t close_today_fee_rate{0};
  std::int64_t close_yesterday_fee_rate{0};
  std::int64_t fee_rate_scale{1000000};
  TimeNs market_max_age_ns{0};
  bool require_market{false};
  bool operator==(const Instrument&) const = default;
};

struct RiskLimit {
  Quantity max_order_quantity{0};
  Money max_order_notional{0};
  Money max_daily_turnover{0};
  Quantity max_net_position{0};
  Quantity max_gross_position{0};
  Quantity max_long_position{0};
  Quantity max_short_position{0};
  bool operator==(const RiskLimit&) const = default;
};

struct RiskConfig {
  Quantity max_order_quantity{0};
  Money max_order_notional{0};
  std::size_t max_orders_per_window{0};
  TimeNs rate_window_ns{1};
  bool allow_short{false};
  bool allow_overdraft{false};
  std::map<std::string, RiskLimit, std::less<>> owner_limits;
  std::map<std::string, RiskLimit, std::less<>> account_limits;
  std::map<std::string, RiskLimit, std::less<>> strategy_limits;
  std::map<std::string, RiskLimit, std::less<>> instrument_limits;
  bool require_complete_limits{false};
  bool require_market{false};
  bool allow_replay_market{false};
  TimeNs market_max_age_ns{0};
  std::size_t cancel_min_samples{0};
  std::size_t reject_min_samples{0};
  std::uint32_t max_cancel_rate_ppm{0};
  std::uint32_t max_reject_rate_ppm{0};
  TimeNs outcome_window_ns{0};
  Money max_daily_loss{0};
  std::uint32_t max_margin_utilization_ppm{0};
  Money max_portfolio_gross_notional{0};
  Money max_portfolio_net_notional{0};
  bool operator==(const RiskConfig&) const = default;
};

struct NewOrderCommand {
  std::string command_id;
  std::string order_id;
  std::string instrument_id;
  Side side{Side::Buy};
  Price price{0};
  Quantity quantity{0};
  TimeNs timestamp_ns{0};
  std::string owner_id;
  std::string account_id;
  std::string strategy_id;
  Offset offset{Offset::Open};
  TimeInForce time_in_force{TimeInForce::GFD};
  OrderPriceType price_type{OrderPriceType::Limit};
  std::string market_instrument_id;
  bool operator==(const NewOrderCommand&) const = default;
};

struct CancelOrderCommand {
  std::string command_id;
  std::string order_id;
  TimeNs timestamp_ns{0};
  bool operator==(const CancelOrderCommand&) const = default;
};

using Command = std::variant<NewOrderCommand, CancelOrderCommand>;

struct ExecutionReport {
  std::string report_id;
  std::string order_id;
  ReportType type{ReportType::Accepted};
  Quantity cumulative_quantity{0};
  Quantity leaves_quantity{0};
  Quantity last_quantity{0};
  Price last_price{0};
  TimeNs timestamp_ns{0};
  std::string text;
  bool poss_dup{false};
  std::string trade_id;
  bool operator==(const ExecutionReport&) const = default;
};

struct BrokerBinding {
  std::string broker_id;
  std::string investor_id;
  std::string trading_day;
  std::string order_ref;
  std::string exchange_id;
  std::string order_sys_id;
  int front_id{0};
  int session_id{0};
  bool operator==(const BrokerBinding&) const = default;
};

struct NewOrderIntent {
  std::string command_id;
  std::string order_id;
  std::string instrument_id;
  Side side{Side::Buy};
  Price price{0};
  Quantity quantity{0};
  std::string owner_id;
  std::string account_id;
  std::string strategy_id;
  Offset offset{Offset::Open};
  TimeInForce time_in_force{TimeInForce::GFD};
  OrderPriceType price_type{OrderPriceType::Limit};
  std::string market_instrument_id;
  BrokerBinding binding;
  bool operator==(const NewOrderIntent&) const = default;
};

struct CancelOrderIntent {
  std::string command_id;
  std::string order_id;
  BrokerBinding binding;
  bool operator==(const CancelOrderIntent&) const = default;
};

struct PositionBucket {
  Quantity quantity{0};
  Quantity close_reserved{0};
  bool operator==(const PositionBucket&) const = default;
};

struct Position {
  PositionBucket long_today;
  PositionBucket long_yesterday;
  PositionBucket short_today;
  PositionBucket short_yesterday;

  Quantity long_quantity() const;
  Quantity short_quantity() const;
  Quantity gross_quantity() const;
  Quantity net_quantity() const;
  PositionBucket& bucket(Side side, Offset offset);
  const PositionBucket& bucket(Side side, Offset offset) const;
  bool operator==(const Position&) const = default;
};

struct Account {
  Money cash{0};
  Money buy_reserved{0};
  std::map<std::string, Position, std::less<>> positions;
  Money margin_reserved{0};
  Money fee_reserved{0};
  std::uint64_t snapshot_generation{0};
  bool operator==(const Account&) const = default;
};

struct Order {
  NewOrderCommand command;
  OrderStatus status{OrderStatus::PendingNew};
  Quantity cumulative_quantity{0};
  Money turnover{0};
  Money buy_reserved{0};
  Quantity close_reserved{0};
  Money margin_reserved{0};
  Money fee_reserved{0};
  Money turnover_reserved{0};
  BrokerBinding binding;
  bool operator==(const Order&) const = default;
};

struct Trade {
  std::string report_id;
  std::string order_id;
  std::string instrument_id;
  Side side{Side::Buy};
  Price price{0};
  Quantity quantity{0};
  TimeNs timestamp_ns{0};
  std::string trade_id;
  Offset offset{Offset::Open};
  std::string owner_id;
  std::string account_id;
  std::string strategy_id;
  bool operator==(const Trade&) const = default;
};

struct CommandRecord {
  Command command;
  Result result;
  bool operator==(const CommandRecord&) const = default;
};

struct RiskPlan {
  NewOrderCommand command;
  Result result;
  Money notional{0};
  Money margin_reserve{0};
  Money fee_reserve{0};
  bool ok() const { return result.ok(); }
  bool operator==(const RiskPlan&) const = default;
};

struct GatewayResult {
  std::string command_id;
  std::string order_id;
  bool accepted{false};
  std::string detail;
  bool operator==(const GatewayResult&) const = default;
};

struct MarketSnapshot {
  std::string instrument_id;
  Price last_price{0};
  Price bid_price{0};
  Price ask_price{0};
  Quantity bid_quantity{0};
  Quantity ask_quantity{0};
  Price upper_limit{0};
  Price lower_limit{0};
  TimeNs exchange_time_ns{0};
  TimeNs receive_time_ns{0};
  std::int64_t sequence{0};
  bool replay{false};
  bool operator==(const MarketSnapshot&) const = default;
};

struct KillSwitchState {
  bool global{false};
  std::string global_reason;
  std::map<std::string, std::string, std::less<>> accounts;
  std::map<std::string, std::string, std::less<>> strategies;
  bool operator==(const KillSwitchState&) const = default;
};

struct RiskControlEvent {
  TimeNs timestamp_ns{0};
  std::string scope;
  std::string key;
  bool enabled{false};
  std::string reason;
  bool operator==(const RiskControlEvent&) const = default;
};

struct PositionAggregate {
  Quantity current_long{0};
  Quantity current_short{0};
  Quantity pending_open_long{0};
  Quantity pending_open_short{0};
  Quantity pending_close_long{0};
  Quantity pending_close_short{0};
  Quantity active_buy{0};
  Quantity active_sell{0};
  bool operator==(const PositionAggregate&) const = default;
};

// Derived from active orders; rebuilt after recovery and intentionally not journaled.
struct ActivePriceIndex {
  std::map<Price, std::size_t, std::less<>> buy_limits;
  std::map<Price, std::size_t, std::less<>> sell_limits;
  std::size_t buy_counterparty{0};
  std::size_t sell_counterparty{0};
  bool operator==(const ActivePriceIndex&) const = default;
};

struct TurnoverUsage {
  Money actual{0};
  Money reserved{0};
  bool operator==(const TurnoverUsage&) const = default;
};

struct RiskOutcome {
  TimeNs timestamp_ns{0};
  std::string account_id;
  std::string strategy_id;
  bool new_order{false};
  bool cancel{false};
  bool rejected{false};
  bool operator==(const RiskOutcome&) const = default;
};

enum class QueryStatus : std::uint8_t { Complete = 1, Failed = 2, Unsupported = 3 };
const char* to_string(QueryStatus status);

struct BrokerOrder {
  NewOrderIntent intent;
  OrderStatus status{OrderStatus::PendingNew};
  Quantity cumulative_quantity{0};
  Quantity leaves_quantity{0};
  bool operator==(const BrokerOrder&) const = default;
};

struct BrokerSnapshot {
  std::uint64_t generation{0};
  std::string trading_day;
  QueryStatus instruments_status{QueryStatus::Unsupported};
  QueryStatus margin_status{QueryStatus::Unsupported};
  QueryStatus fee_status{QueryStatus::Unsupported};
  QueryStatus funds_status{QueryStatus::Unsupported};
  QueryStatus positions_status{QueryStatus::Unsupported};
  QueryStatus orders_status{QueryStatus::Unsupported};
  QueryStatus trades_status{QueryStatus::Unsupported};
  std::vector<Instrument> instruments;
  Account account;
  std::vector<BrokerOrder> orders;
  std::vector<Trade> trades;
  std::string error;
  bool complete() const;
  bool operator==(const BrokerSnapshot&) const = default;
};

struct OmsState {
  Account account;
  std::map<std::string, Order, std::less<>> orders;
  std::map<std::string, CommandRecord, std::less<>> commands;
  std::map<std::string, ExecutionReport, std::less<>> reports;
  std::vector<Trade> trades;
  std::set<std::string, std::less<>> reconcile_required;
  bool session_connected{false};
  std::vector<TimeNs> rate_timestamps;
  std::uint64_t journal_sequence{0};
  std::string trading_day;
  TurnoverUsage daily_turnover;
  std::map<std::string, TurnoverUsage, std::less<>> owner_turnover;
  std::map<std::string, TurnoverUsage, std::less<>> account_turnover;
  std::map<std::string, TurnoverUsage, std::less<>> strategy_turnover;
  std::map<std::string, TurnoverUsage, std::less<>> instrument_turnover;
  KillSwitchState kill_switch;
  std::map<std::string, MarketSnapshot, std::less<>> markets;
  std::map<std::string, QueryStatus, std::less<>> snapshot_health;
  std::map<std::string, std::set<std::string, std::less<>>, std::less<>> active_orders;
  std::map<std::string, ActivePriceIndex, std::less<>> active_prices;
  std::map<std::string, PositionAggregate, std::less<>> exposure;
  std::vector<RiskOutcome> outcomes;
  std::uint64_t broker_snapshot_generation{0};
  bool operator==(const OmsState&) const = default;
};

std::string scope_key(std::string_view account_id, std::string_view instrument_id);

}  // namespace oms
