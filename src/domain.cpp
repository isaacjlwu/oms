#include "oms/domain.h"

#include <stdexcept>

namespace oms {

bool terminal(OrderStatus status) {
  return status == OrderStatus::Filled || status == OrderStatus::Canceled ||
         status == OrderStatus::Rejected;
}

bool active(OrderStatus status) { return !terminal(status); }

const char* to_string(OrderStatus status) {
  switch (status) {
    case OrderStatus::PendingNew: return "PendingNew";
    case OrderStatus::Accepted: return "Accepted";
    case OrderStatus::PartiallyFilled: return "PartiallyFilled";
    case OrderStatus::Filled: return "Filled";
    case OrderStatus::PendingCancel: return "PendingCancel";
    case OrderStatus::Canceled: return "Canceled";
    case OrderStatus::Rejected: return "Rejected";
  }
  return "Unknown";
}

const char* to_string(RiskReason reason) {
  switch (reason) {
    case RiskReason::None: return "None";
    case RiskReason::InvalidField: return "InvalidField";
    case RiskReason::UnknownInstrument: return "UnknownInstrument";
    case RiskReason::InvalidTick: return "InvalidTick";
    case RiskReason::InvalidLot: return "InvalidLot";
    case RiskReason::PriceBand: return "PriceBand";
    case RiskReason::PriceDeviation: return "PriceDeviation";
    case RiskReason::QuantityLimit: return "QuantityLimit";
    case RiskReason::NotionalLimit: return "NotionalLimit";
    case RiskReason::OrderRate: return "OrderRate";
    case RiskReason::InsufficientCash: return "InsufficientCash";
    case RiskReason::InsufficientPosition: return "InsufficientPosition";
    case RiskReason::NumericOverflow: return "NumericOverflow";
    case RiskReason::PositionLimit: return "PositionLimit";
    case RiskReason::DailyTurnoverLimit: return "DailyTurnoverLimit";
    case RiskReason::SelfTrade: return "SelfTrade";
    case RiskReason::KillSwitch: return "KillSwitch";
    case RiskReason::StaleMarket: return "StaleMarket";
    case RiskReason::MissingMarket: return "MissingMarket";
    case RiskReason::CancelRate: return "CancelRate";
    case RiskReason::RejectRate: return "RejectRate";
    case RiskReason::SnapshotIncomplete: return "SnapshotIncomplete";
    case RiskReason::Configuration: return "Configuration";
    case RiskReason::PositionBucket: return "PositionBucket";
    case RiskReason::ReplayMarket: return "ReplayMarket";
    case RiskReason::DailyLossLimit: return "DailyLossLimit";
    case RiskReason::MarginUtilization: return "MarginUtilization";
    case RiskReason::PortfolioGross: return "PortfolioGross";
    case RiskReason::PortfolioNet: return "PortfolioNet";
  }
  return "Unknown";
}

const char* to_string(QueryStatus status) {
  switch (status) {
    case QueryStatus::Complete: return "Complete";
    case QueryStatus::Failed: return "Failed";
    case QueryStatus::Unsupported: return "Unsupported";
  }
  return "Unknown";
}

Quantity Position::long_quantity() const { return long_today.quantity + long_yesterday.quantity; }
Quantity Position::short_quantity() const { return short_today.quantity + short_yesterday.quantity; }
Quantity Position::gross_quantity() const { return long_quantity() + short_quantity(); }
Quantity Position::net_quantity() const { return long_quantity() - short_quantity(); }

PositionBucket& Position::bucket(Side side, Offset offset) {
  if (offset == Offset::Open) {
    throw std::invalid_argument("open offset does not identify a close bucket");
  }
  const bool today = offset == Offset::CloseToday;
  if (side == Side::Buy) {
    return today ? short_today : short_yesterday;
  }
  return today ? long_today : long_yesterday;
}

const PositionBucket& Position::bucket(Side side, Offset offset) const {
  return const_cast<Position*>(this)->bucket(side, offset);
}

bool BrokerSnapshot::complete() const {
  return instruments_status == QueryStatus::Complete && margin_status == QueryStatus::Complete &&
         fee_status == QueryStatus::Complete && funds_status == QueryStatus::Complete &&
         positions_status == QueryStatus::Complete && orders_status == QueryStatus::Complete &&
         trades_status == QueryStatus::Complete;
}

std::string scope_key(std::string_view account_id, std::string_view instrument_id) {
  std::string key(account_id);
  key.push_back('\x1f');
  key.append(instrument_id);
  return key;
}

}  // namespace oms
