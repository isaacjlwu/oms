#include "oms/openctp_gateway.h"

#include "ThostFtdcTraderApi.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace oms {
namespace {

TimeNs event_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool error_response(const CThostFtdcRspInfoField* response) {
  return response != nullptr && response->ErrorID != 0;
}

template <std::size_t N>
void set_field(char (&field)[N], const std::string& value) {
  if (value.size() >= N) {
    throw std::invalid_argument("OpenCTP field is too long");
  }
  std::memcpy(field, value.c_str(), value.size() + 1);
}

std::int64_t parse_order_ref(const char* text) {
  std::int64_t value = 0;
  const std::string_view view(text == nullptr ? "" : text);
  const auto parsed = std::from_chars(view.data(), view.data() + view.size(), value);
  return view.empty() || parsed.ec != std::errc{} || parsed.ptr != view.data() + view.size()
             ? 1
             : value;
}

std::string order_status_name(char status) {
  switch (status) {
    case THOST_FTDC_OST_AllTraded:
      return "AllTraded";
    case THOST_FTDC_OST_NoTradeQueueing:
      return "NoTradeQueueing";
    case THOST_FTDC_OST_PartTradedQueueing:
      return "PartTradedQueueing";
    case THOST_FTDC_OST_Canceled:
      return "Canceled";
    case THOST_FTDC_OST_NoTradeNotQueueing:
      return "NoTradeNotQueueing";
    case THOST_FTDC_OST_PartTradedNotQueueing:
      return "PartTradedNotQueueing";
    case THOST_FTDC_OST_NotTouched:
      return "NotTouched";
    case THOST_FTDC_OST_Touched:
      return "Touched";
    case THOST_FTDC_OST_Unknown:
      return "Unknown";
    default:
      return "Unrecognized";
  }
}

std::string order_price_type_name(char type) {
  switch (type) {
    case THOST_FTDC_OPT_LimitPrice:
      return "LimitPrice";
    case THOST_FTDC_OPT_AskPrice1:
      return "AskPrice1";
    case THOST_FTDC_OPT_BidPrice1:
      return "BidPrice1";
    default:
      return "Other";
  }
}

int send_authenticate(CThostFtdcTraderApi& api, const OpenCtpConfig& config, int request_id) {
  CThostFtdcReqAuthenticateField request{};
  set_field(request.BrokerID, config.broker_id);
  set_field(request.UserID, config.user_id);
  set_field(request.AuthCode, config.auth_code);
  set_field(request.AppID, config.app_id);
  return api.ReqAuthenticate(&request, request_id);
}

int send_login(CThostFtdcTraderApi& api, const OpenCtpConfig& config, int request_id) {
  CThostFtdcReqUserLoginField request{};
  set_field(request.BrokerID, config.broker_id);
  set_field(request.UserID, config.user_id);
  set_field(request.Password, config.password);
  return api.ReqUserLogin(&request, request_id);
}

int send_settlement(CThostFtdcTraderApi& api, const OpenCtpConfig& config, int request_id) {
  CThostFtdcSettlementInfoConfirmField request{};
  set_field(request.BrokerID, config.broker_id);
  set_field(request.InvestorID, config.user_id);
  return api.ReqSettlementInfoConfirm(&request, request_id);
}

}  // namespace

namespace openctp_detail {

bool price_to_ctp(Price price, Price tick, double& converted) {
  constexpr Price kMaxExactInteger = Price{1} << 53;
  if (price <= 0 || tick <= 0 || price % tick != 0 || price > kMaxExactInteger) {
    return false;
  }
  converted = static_cast<double>(price);
  if (!std::isfinite(converted) || converted <= 0) {
    return false;
  }
  return converted == static_cast<double>(price);
}

char ctp_order_price_type(OpenCtpPriceType type, Side side) {
  if (type == OpenCtpPriceType::Counterparty) {
    return side == Side::Buy ? THOST_FTDC_OPT_AskPrice1 : THOST_FTDC_OPT_BidPrice1;
  }
  return THOST_FTDC_OPT_LimitPrice;
}

char ctp_order_price_type(OrderPriceType type, Side side) {
  if (type == OrderPriceType::Counterparty) {
    return side == Side::Buy ? THOST_FTDC_OPT_AskPrice1 : THOST_FTDC_OPT_BidPrice1;
  }
  return THOST_FTDC_OPT_LimitPrice;
}

char ctp_offset(Offset offset) {
  switch (offset) {
    case Offset::Open: return THOST_FTDC_OF_Open;
    case Offset::CloseToday: return THOST_FTDC_OF_CloseToday;
    case Offset::CloseYesterday: return THOST_FTDC_OF_CloseYesterday;
    default: return '\0';
  }
}

char ctp_time_condition(TimeInForce time_in_force) {
  switch (time_in_force) {
    case TimeInForce::GFD: return THOST_FTDC_TC_GFD;
    case TimeInForce::IOC: return THOST_FTDC_TC_IOC;
    default: return '\0';
  }
}

std::optional<Instrument> translate_instrument(const CThostFtdcInstrumentField& field) {
  Price tick = 0;
  if (field.InstrumentID[0] == '\0' || field.VolumeMultiple <= 0 ||
      !integer_from_ctp(field.PriceTick, tick) || tick <= 0) {
    return std::nullopt;
  }
  Instrument instrument;
  instrument.id = field.InstrumentID;
  instrument.tick_size = tick;
  instrument.lot_size = 1;
  instrument.lower_limit = 1;
  instrument.volume_multiple = field.VolumeMultiple;
  return instrument;
}

bool apply_margin_rate(Instrument& instrument, const CThostFtdcInstrumentMarginRateField& margin) {
  if (instrument.id.empty() || instrument.id != margin.InstrumentID ||
      margin.HedgeFlag != THOST_FTDC_HF_Speculation ||
      margin.LongMarginRatioByVolume != 0 || margin.ShortMarginRatioByVolume != 0) {
    return false;
  }
  return ratio_from_ctp(margin.LongMarginRatioByMoney, instrument.margin_rate_scale,
                        instrument.long_margin_rate) &&
         ratio_from_ctp(margin.ShortMarginRatioByMoney, instrument.margin_rate_scale,
                        instrument.short_margin_rate);
}

bool apply_commission_rate(Instrument& instrument,
                           const CThostFtdcInstrumentCommissionRateField& commission) {
  if (instrument.id.empty() || instrument.id != commission.InstrumentID) {
    return false;
  }
  Money open = 0;
  Money close = 0;
  Money close_today = 0;
  if (!integer_from_ctp(commission.OpenRatioByVolume, open) || open < 0 ||
      !integer_from_ctp(commission.CloseRatioByVolume, close) || close < 0 ||
      !integer_from_ctp(commission.CloseTodayRatioByVolume, close_today) || close_today < 0 ||
      !ratio_from_ctp(commission.OpenRatioByMoney, instrument.fee_rate_scale,
                      instrument.open_fee_rate) ||
      !ratio_from_ctp(commission.CloseRatioByMoney, instrument.fee_rate_scale,
                      instrument.close_fee_rate) ||
      !ratio_from_ctp(commission.CloseTodayRatioByMoney, instrument.fee_rate_scale,
                      instrument.close_today_fee_rate)) {
    return false;
  }
  instrument.open_fee = open;
  instrument.close_fee = close;
  instrument.close_today_fee = close_today;
  instrument.close_yesterday_fee = close;
  instrument.close_yesterday_fee_rate = instrument.close_fee_rate;
  return true;
}

bool apply_position(Account& account, const CThostFtdcInvestorPositionField& field) {
  if (field.InstrumentID[0] == '\0' || field.Position < 0 || field.YdPosition < 0 ||
      field.TodayPosition < 0 ||
      static_cast<std::int64_t>(field.YdPosition) + field.TodayPosition != field.Position ||
      (field.PosiDirection != THOST_FTDC_PD_Long && field.PosiDirection != THOST_FTDC_PD_Short)) {
    return false;
  }
  PositionBucket& today = account.positions[field.InstrumentID].bucket(
      field.PosiDirection == THOST_FTDC_PD_Long ? Side::Sell : Side::Buy, Offset::CloseToday);
  PositionBucket& yesterday = account.positions[field.InstrumentID].bucket(
      field.PosiDirection == THOST_FTDC_PD_Long ? Side::Sell : Side::Buy, Offset::CloseYesterday);
  if (today.quantity > std::numeric_limits<Quantity>::max() - field.TodayPosition ||
      yesterday.quantity > std::numeric_limits<Quantity>::max() - field.YdPosition) {
    return false;
  }
  today.quantity += field.TodayPosition;
  yesterday.quantity += field.YdPosition;
  return true;
}

std::optional<BrokerOrder> translate_broker_order(const CThostFtdcOrderField& field,
                                                  const std::string& order_id, Price tick) {
  if (order_id.empty() || field.OrderRef[0] == '\0' || field.InstrumentID[0] == '\0' ||
      field.VolumeTotalOriginal <= 0 || field.VolumeTraded < 0 || field.VolumeTotal < 0 ||
      field.VolumeTraded > field.VolumeTotalOriginal ||
      field.VolumeTotal != field.VolumeTotalOriginal - field.VolumeTraded ||
      field.CombOffsetFlag[1] != '\0' || field.CombHedgeFlag[0] != THOST_FTDC_HF_Speculation) {
    return std::nullopt;
  }
  BrokerOrder result;
  NewOrderIntent& intent = result.intent;
  intent.command_id = "ctp-adopt:" + order_id;
  intent.order_id = order_id;
  intent.instrument_id = field.InstrumentID;
  intent.market_instrument_id = field.InstrumentID;
  intent.account_id = field.InvestorID;
  intent.quantity = field.VolumeTotalOriginal;
  if (field.Direction == THOST_FTDC_D_Buy) {
    intent.side = Side::Buy;
  } else if (field.Direction == THOST_FTDC_D_Sell) {
    intent.side = Side::Sell;
  } else {
    return std::nullopt;
  }
  switch (field.CombOffsetFlag[0]) {
    case THOST_FTDC_OF_Open: intent.offset = Offset::Open; break;
    case THOST_FTDC_OF_CloseToday: intent.offset = Offset::CloseToday; break;
    case THOST_FTDC_OF_CloseYesterday: intent.offset = Offset::CloseYesterday; break;
    default: return std::nullopt;
  }
  if (field.TimeCondition == THOST_FTDC_TC_GFD) {
    intent.time_in_force = TimeInForce::GFD;
  } else if (field.TimeCondition == THOST_FTDC_TC_IOC) {
    intent.time_in_force = TimeInForce::IOC;
  } else {
    return std::nullopt;
  }
  if (field.OrderPriceType == THOST_FTDC_OPT_LimitPrice) {
    intent.price_type = OrderPriceType::Limit;
    // TTS can echo a prior counterparty order as LimitPrice with a zero price.
    // Preserve that external observation for adoption/cancel; new-order risk still requires price > 0.
    if (field.LimitPrice != 0 && !price_from_ctp(field.LimitPrice, tick, intent.price)) {
      return std::nullopt;
    }
  } else if (field.OrderPriceType == THOST_FTDC_OPT_AskPrice1 ||
             field.OrderPriceType == THOST_FTDC_OPT_BidPrice1) {
    intent.price_type = OrderPriceType::Counterparty;
    if (field.LimitPrice != 0 && !price_from_ctp(field.LimitPrice, tick, intent.price)) {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  intent.binding = BrokerBinding{field.BrokerID, field.InvestorID, field.TradingDay,
                                 field.OrderRef, field.ExchangeID, field.OrderSysID,
                                 field.FrontID, field.SessionID};
  if (field.OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected) {
    result.status = OrderStatus::Rejected;
  } else {
    switch (field.OrderStatus) {
      case THOST_FTDC_OST_NoTradeQueueing:
      case THOST_FTDC_OST_NotTouched:
      case THOST_FTDC_OST_Touched:
        result.status = OrderStatus::Accepted;
        break;
      case THOST_FTDC_OST_PartTradedQueueing:
        result.status = OrderStatus::PartiallyFilled;
        break;
      case THOST_FTDC_OST_AllTraded:
        result.status = OrderStatus::Filled;
        break;
      case THOST_FTDC_OST_Canceled:
      case THOST_FTDC_OST_NoTradeNotQueueing:
      case THOST_FTDC_OST_PartTradedNotQueueing:
        result.status = OrderStatus::Canceled;
        break;
      default:
        return std::nullopt;
    }
  }
  result.cumulative_quantity = field.VolumeTraded;
  result.leaves_quantity = field.VolumeTotal;
  return result;
}

std::optional<Trade> translate_broker_trade(const CThostFtdcTradeField& field,
                                            const std::string& order_id, Price tick,
                                            TimeNs timestamp_ns) {
  if (order_id.empty() || field.TradeID[0] == '\0' || field.InstrumentID[0] == '\0' ||
      field.Volume <= 0) {
    return std::nullopt;
  }
  Trade result;
  result.report_id = "ctp-snapshot-trade:" + std::string(field.ExchangeID) + ":" + field.TradeID;
  result.order_id = order_id;
  result.instrument_id = field.InstrumentID;
  result.account_id = field.InvestorID;
  result.quantity = field.Volume;
  result.timestamp_ns = timestamp_ns;
  result.trade_id = field.TradeID;
  if (!price_from_ctp(field.Price, tick, result.price)) {
    return std::nullopt;
  }
  if (field.Direction == THOST_FTDC_D_Buy) {
    result.side = Side::Buy;
  } else if (field.Direction == THOST_FTDC_D_Sell) {
    result.side = Side::Sell;
  } else {
    return std::nullopt;
  }
  switch (field.OffsetFlag) {
    case THOST_FTDC_OF_Open: result.offset = Offset::Open; break;
    case THOST_FTDC_OF_CloseToday: result.offset = Offset::CloseToday; break;
    case THOST_FTDC_OF_CloseYesterday: result.offset = Offset::CloseYesterday; break;
    default: return std::nullopt;
  }
  return result;
}

bool integer_from_ctp(double value, std::int64_t& converted) {
  constexpr long double kMaxExactInteger = static_cast<long double>(Price{1} << 53);
  if (!std::isfinite(value)) {
    return false;
  }
  const long double input = static_cast<long double>(value);
  const long double nearest = std::round(input);
  if (std::abs(input - nearest) > 0.000001L || std::abs(nearest) > kMaxExactInteger) {
    return false;
  }
  converted = static_cast<std::int64_t>(nearest);
  return static_cast<double>(converted) == value ||
         std::abs(static_cast<long double>(static_cast<double>(converted)) - input) <= 0.000001L;
}

bool available_from_ctp(double value, Money& converted) {
  constexpr long double kMaxExactInteger = static_cast<long double>(Price{1} << 53);
  if (!std::isfinite(value)) {
    return false;
  }
  const long double input = static_cast<long double>(value);
  const long double nearest = std::round(input);
  const long double conservative =
      std::abs(input - nearest) <= 0.000001L ? nearest : std::floor(input);
  if (std::abs(conservative) > kMaxExactInteger) {
    return false;
  }
  converted = static_cast<std::int64_t>(conservative);
  return true;
}

bool ratio_from_ctp(double ratio, std::int64_t scale, std::int64_t& converted) {
  if (!std::isfinite(ratio) || ratio < 0 || scale <= 0) {
    return false;
  }
  const long double scaled = static_cast<long double>(ratio) * scale;
  const long double nearest = std::round(scaled);
  if (scaled > static_cast<long double>(Price{1} << 53) ||
      std::abs(scaled - nearest) > 0.0001L || (ratio > 0 && nearest == 0)) {
    return false;
  }
  converted = static_cast<std::int64_t>(nearest);
  return true;
}

bool price_from_ctp(double price, Price tick, Price& converted) {
  if (price <= 0 || tick <= 0 || !integer_from_ctp(price, converted) || converted <= 0 ||
      converted % tick != 0) {
    return false;
  }
  double roundtrip = 0;
  return price_to_ctp(converted, tick, roundtrip) && std::abs(roundtrip - price) <= 0.000001;
}

std::optional<ExecutionReport> translate_order(const CThostFtdcOrderField& order,
                                               const std::string& order_id,
                                               TimeNs timestamp_ns) {
  ExecutionReport report;
  report.order_id = order_id;
  report.report_id = "ctp-order:" + std::string(order.OrderRef) + ":" +
                     std::to_string(order.NotifySequence) + ":" + order.OrderStatus;
  report.cumulative_quantity = order.VolumeTraded;
  report.leaves_quantity = order.VolumeTotal;
  report.timestamp_ns = timestamp_ns;

  if (order.OrderSubmitStatus == THOST_FTDC_OSS_InsertRejected) {
    report.type = ReportType::Rejected;
    return report;
  }
  switch (order.OrderStatus) {
    case THOST_FTDC_OST_NoTradeQueueing:
    case THOST_FTDC_OST_PartTradedQueueing:
      report.type = ReportType::Accepted;
      return report;
    case THOST_FTDC_OST_Canceled:
    case THOST_FTDC_OST_NoTradeNotQueueing:
    case THOST_FTDC_OST_PartTradedNotQueueing:
      report.type = ReportType::Canceled;
      return report;
    default:
      return std::nullopt;
  }
}

std::optional<ExecutionReport> translate_trade(const CThostFtdcTradeField& trade,
                                               const std::string& order_id, Price tick,
                                               Quantity previous_cumulative,
                                               Quantity original_quantity,
                                               TimeNs timestamp_ns) {
  if (trade.Volume <= 0 || original_quantity <= 0 || previous_cumulative < 0 ||
      previous_cumulative > original_quantity || trade.Volume > original_quantity - previous_cumulative) {
    return std::nullopt;
  }
  Price price = 0;
  if (!price_from_ctp(trade.Price, tick, price)) {
    return std::nullopt;
  }
  ExecutionReport report;
  report.report_id = "ctp-trade:" + std::string(trade.OrderRef) + ":" + trade.TradeID;
  report.order_id = order_id;
  report.type = ReportType::Trade;
  report.cumulative_quantity = previous_cumulative + trade.Volume;
  report.leaves_quantity = original_quantity - report.cumulative_quantity;
  report.last_quantity = trade.Volume;
  report.last_price = price;
  report.timestamp_ns = timestamp_ns;
  report.trade_id = trade.TradeID;
  return report;
}

}  // namespace openctp_detail

class OpenCtpGateway::Impl final : public CThostFtdcTraderSpi {
 public:
  explicit Impl(OpenCtpConfig config) : config_(std::move(config)) {}

  ~Impl() { disconnect(); }

  void OnFrontConnected() override {
    int request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_ || stage_ != Stage::WaitingFront) {
        return;
      }
      stage_ = Stage::Authenticating;
      request_id = ++request_id_;
    }
    const int result = send_authenticate(*api_, config_, request_id);
    if (result != 0) {
      fail("authenticate_request:" + std::to_string(result));
    }
  }

  void OnFrontDisconnected(int reason) override {
    fail("front_disconnected:" + std::to_string(reason));
  }

  void OnRspAuthenticate(CThostFtdcRspAuthenticateField*, CThostFtdcRspInfoField* response,
                         int, bool) override {
    if (error_response(response)) {
      fail("authenticate_response:" + std::to_string(response->ErrorID));
      return;
    }
    int request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_ || stage_ != Stage::Authenticating) {
        return;
      }
      stage_ = Stage::LoggingIn;
      request_id = ++request_id_;
    }
    const int result = send_login(*api_, config_, request_id);
    if (result != 0) {
      fail("login_request:" + std::to_string(result));
    }
  }

  void OnRspUserLogin(CThostFtdcRspUserLoginField* login, CThostFtdcRspInfoField* response,
                      int, bool) override {
    if (error_response(response) || login == nullptr) {
      fail("login_response:" + std::to_string(response == nullptr ? -1 : response->ErrorID));
      return;
    }
    int request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_ || stage_ != Stage::LoggingIn) {
        return;
      }
      front_id_ = login->FrontID;
      session_id_ = login->SessionID;
      trading_day_ = login->TradingDay;
      next_order_ref_ = parse_order_ref(login->MaxOrderRef);
      if (next_order_ref_ < 1) {
        next_order_ref_ = 1;
      }
      stage_ = Stage::Confirming;
      request_id = ++request_id_;
    }
    const int result = send_settlement(*api_, config_, request_id);
    if (result != 0) {
      fail("settlement_request:" + std::to_string(result));
    }
  }

  void OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField*,
                                  CThostFtdcRspInfoField* response, int, bool) override {
    if (error_response(response)) {
      fail("settlement_response:" + std::to_string(response->ErrorID));
      return;
    }
    int session_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_ || stage_ != Stage::Confirming) {
        return;
      }
      stage_ = Stage::Ready;
      session_id = session_id_;
    }
    cv_.notify_all();
    ExecutionReport report;
    report.report_id = "ctp-session-connected:" + std::to_string(session_id);
    report.type = ReportType::SessionConnected;
    report.timestamp_ns = event_now_ns();
    emit(report);
  }

  void OnRspQryOrder(CThostFtdcOrderField* order, CThostFtdcRspInfoField* response,
                     int request_id, bool is_last) override {
    if (snapshot_order_callback(order, response, request_id, is_last)) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!query_ || query_->order_request_id != request_id || query_->order_done) {
        return;
      }
      if (error_response(response)) {
        query_->result.error = "order_query_response:" + std::to_string(response->ErrorID);
        query_->order_done = true;
        query_->trade_done = true;
      } else {
        if (order != nullptr) {
          const auto reference = references_.find(order->OrderRef);
          if (reference != references_.end() && reference->second == query_->order_id) {
            query_->result.order_found = true;
            query_->result.order_status = order_status_name(order->OrderStatus);
            query_->result.order_price_type = order_price_type_name(order->OrderPriceType);
            query_->result.volume_total_original = order->VolumeTotalOriginal;
            query_->result.volume_traded = order->VolumeTraded;
            query_->result.volume_total = order->VolumeTotal;
          }
        }
        if (is_last) {
          query_->order_done = true;
          query_->result.order_complete = true;
        }
      }
    }
    cv_.notify_all();
  }

  void OnRspQryTrade(CThostFtdcTradeField* trade, CThostFtdcRspInfoField* response,
                     int request_id, bool is_last) override {
    if (snapshot_trade_callback(trade, response, request_id, is_last)) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!query_ || query_->trade_request_id != request_id || query_->trade_done) {
        return;
      }
      if (error_response(response)) {
        query_->result.error = "trade_query_response:" + std::to_string(response->ErrorID);
        query_->trade_done = true;
      } else {
        if (trade != nullptr) {
          const auto reference = references_.find(trade->OrderRef);
          if (reference != references_.end() && reference->second == query_->order_id) {
            Price price = 0;
            if (trade->Volume <= 0 ||
                !openctp_detail::price_from_ctp(trade->Price, config_.price_tick, price)) {
              query_->result.error = "trade_query_invalid_value";
            } else {
              ++query_->result.trade_count;
              query_->result.trade_volume += trade->Volume;
              query_->result.last_trade_price = price;
            }
          }
        }
        if (is_last) {
          query_->trade_done = true;
          query_->result.trade_complete = true;
        }
      }
    }
    cv_.notify_all();
  }

  void OnRspQryInstrument(CThostFtdcInstrumentField* instrument,
                          CThostFtdcRspInfoField* response, int request_id,
                          bool is_last) override {
    on_snapshot(SnapshotKind::Instruments, instrument, response, request_id, is_last,
                &QueryState::instruments);
  }

  void OnRspQryInstrumentMarginRate(CThostFtdcInstrumentMarginRateField* margin,
                                    CThostFtdcRspInfoField* response, int request_id,
                                    bool is_last) override {
    on_snapshot(SnapshotKind::Margin, margin, response, request_id, is_last,
                &QueryState::margins);
  }

  void OnRspQryInstrumentCommissionRate(CThostFtdcInstrumentCommissionRateField* commission,
                                        CThostFtdcRspInfoField* response, int request_id,
                                        bool is_last) override {
    on_snapshot(SnapshotKind::Fee, commission, response, request_id, is_last,
                &QueryState::commissions);
  }

  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* account,
                              CThostFtdcRspInfoField* response, int request_id,
                              bool is_last) override {
    on_snapshot(SnapshotKind::Funds, account, response, request_id, is_last,
                &QueryState::accounts);
  }

  void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* position,
                                CThostFtdcRspInfoField* response, int request_id,
                                bool is_last) override {
    on_snapshot(SnapshotKind::Positions, position, response, request_id, is_last,
                &QueryState::positions);
  }

  void OnRspOrderInsert(CThostFtdcInputOrderField* input, CThostFtdcRspInfoField* response,
                        int request_id, bool) override {
    if (error_response(response)) {
      reject_order(input == nullptr ? "" : input->OrderRef,
                   "rsp-insert:" + std::to_string(request_id) + ":" +
                       std::to_string(response->ErrorID),
                   "order_insert_response:" + std::to_string(response->ErrorID));
    }
  }

  void OnErrRtnOrderInsert(CThostFtdcInputOrderField* input,
                           CThostFtdcRspInfoField* response) override {
    reject_order(input == nullptr ? "" : input->OrderRef,
                 "err-insert:" + std::to_string(response == nullptr ? -1 : response->ErrorID),
                 "order_insert_async:" +
                     std::to_string(response == nullptr ? -1 : response->ErrorID));
  }

  void OnRspOrderAction(CThostFtdcInputOrderActionField* input,
                        CThostFtdcRspInfoField* response, int request_id, bool) override {
    if (error_response(response)) {
      reject_cancel(input == nullptr ? "" : input->OrderRef,
                    "rsp-action:" + std::to_string(request_id) + ":" +
                        std::to_string(response->ErrorID),
                    "order_action_response:" + std::to_string(response->ErrorID));
    }
  }

  void OnErrRtnOrderAction(CThostFtdcOrderActionField* input,
                           CThostFtdcRspInfoField* response) override {
    reject_cancel(input == nullptr ? "" : input->OrderRef,
                  "err-action:" + std::to_string(response == nullptr ? -1 : response->ErrorID),
                  "order_action_async:" +
                      std::to_string(response == nullptr ? -1 : response->ErrorID));
  }

  void OnRtnOrder(CThostFtdcOrderField* order) override {
    if (order == nullptr) {
      return;
    }
    std::optional<ExecutionReport> report;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto reference = references_.find(order->OrderRef);
      if (stopped_ || reference == references_.end()) {
        return;
      }
      TrackedOrder& tracked = orders_.at(reference->second);
      tracked.order_sys_id = order->OrderSysID;
      tracked.intent.binding = BrokerBinding{order->BrokerID, order->InvestorID, order->TradingDay,
                                             order->OrderRef, order->ExchangeID, order->OrderSysID,
                                             order->FrontID, order->SessionID};
      if (tracked.first_callback_ns == 0) {
        tracked.first_callback_ns = event_now_ns();
      }
      if (tracked.terminal) {
        return;
      }
      report = openctp_detail::translate_order(*order, reference->second, event_now_ns());
      if (report && (report->type == ReportType::Rejected || report->type == ReportType::Canceled)) {
        tracked.terminal = true;
        tracked.canceled = report->type == ReportType::Canceled;
      }
      if (!report && order->OrderStatus != THOST_FTDC_OST_AllTraded &&
          order->OrderStatus != THOST_FTDC_OST_NotTouched &&
          order->OrderStatus != THOST_FTDC_OST_Touched &&
          order->OrderStatus != THOST_FTDC_OST_Unknown) {
        report.emplace();
        report->report_id = "ctp-reconcile:" + std::string(order->OrderRef) + ":" +
                            std::to_string(order->NotifySequence);
        report->order_id = reference->second;
        report->type = ReportType::ReconcileRequired;
        report->timestamp_ns = event_now_ns();
      }
    }
    if (report) {
      emit(*report);
    }
  }

  void OnRtnTrade(CThostFtdcTradeField* trade) override {
    if (trade == nullptr) {
      return;
    }
    std::optional<ExecutionReport> report;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto reference = references_.find(trade->OrderRef);
      if (stopped_ || reference == references_.end()) {
        return;
      }
      TrackedOrder& tracked = orders_.at(reference->second);
      if (tracked.terminal && !tracked.canceled) {
        report.emplace();
        report->report_id = "ctp-late-trade:" + std::string(trade->OrderRef) + ":" + trade->TradeID;
        report->order_id = reference->second;
        report->type = ReportType::ReconcileRequired;
        report->timestamp_ns = event_now_ns();
      } else {
        report = openctp_detail::translate_trade(*trade, reference->second, config_.price_tick,
                                                 tracked.cumulative, tracked.intent.quantity,
                                                 event_now_ns());
        if (report) {
          tracked.cumulative = report->cumulative_quantity;
          if (tracked.cumulative == tracked.intent.quantity) {
            tracked.terminal = true;
          }
        } else {
          report.emplace();
          report->report_id = "ctp-invalid-trade:" + std::string(trade->OrderRef) + ":" +
                              trade->TradeID;
          report->order_id = reference->second;
          report->type = ReportType::ReconcileRequired;
          report->timestamp_ns = event_now_ns();
        }
      }
    }
    emit(*report);
  }

  bool connect() {
    if (config_.front_address.empty() || config_.user_id.empty() || config_.password.empty() ||
        config_.flow_path.empty() || config_.exchange_id.empty() || config_.timeout_ms <= 0) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stage_ != Stage::Created) {
        return stage_ == Stage::Ready;
      }
    }
    std::filesystem::create_directories(config_.flow_path);
    api_ = CThostFtdcTraderApi::CreateFtdcTraderApi(config_.flow_path.c_str());
    if (api_ == nullptr) {
      fail("create_api");
      return false;
    }
    api_->RegisterSpi(this);
    api_->SubscribePrivateTopic(THOST_TERT_QUICK);
    api_->SubscribePublicTopic(THOST_TERT_QUICK);
    api_->RegisterFront(const_cast<char*>(config_.front_address.c_str()));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stage_ = Stage::WaitingFront;
    }
    api_->Init();
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(config_.timeout_ms), [this] {
          return stage_ == Stage::Ready || stage_ == Stage::Failed;
        })) {
      stage_ = Stage::Failed;
      last_error_ = "connect_timeout";
      return false;
    }
    return stage_ == Stage::Ready;
  }

  void disconnect() {
    CThostFtdcTraderApi* api = nullptr;
    bool was_ready = false;
    int session_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
      was_ready = stage_ == Stage::Ready;
      session_id = session_id_;
      if (query_) {
        query_->result.error = "disconnect";
        query_->order_done = true;
        query_->trade_done = true;
        if (query_->mode == QueryMode::Snapshot) {
          query_->snapshot.error = "disconnect";
          snapshot_status(query_->snapshot, query_->snapshot_kind) = QueryStatus::Failed;
          query_->snapshot_done = true;
        }
      }
      stage_ = Stage::Closed;
      api = std::exchange(api_, nullptr);
    }
    cv_.notify_all();
    if (was_ready) {
      ExecutionReport report;
      report.report_id = "ctp-session-disconnected:" + std::to_string(session_id);
      report.type = ReportType::SessionDisconnected;
      report.timestamp_ns = event_now_ns();
      emit(report);
    }
    if (api != nullptr) {
      api->RegisterSpi(nullptr);
      api->Release();
    }
  }

  bool connected() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stage_ == Stage::Ready;
  }

  bool send_new(const NewOrderIntent& intent) {
    double price = 0;
    if (!openctp_detail::price_to_ctp(intent.price, config_.price_tick, price)) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const char offset = openctp_detail::ctp_offset(intent.offset);
    const char time_condition = openctp_detail::ctp_time_condition(intent.time_in_force);
    if (stage_ != Stage::Ready || intent.quantity <= 0 || offset == '\0' || time_condition == '\0' ||
        (intent.price_type != OrderPriceType::Limit && intent.price_type != OrderPriceType::Counterparty) ||
        intent.quantity > std::numeric_limits<int>::max() || orders_.contains(intent.order_id) ||
        next_order_ref_ <= 0 || next_order_ref_ == std::numeric_limits<std::int64_t>::max()) {
      return false;
    }
    const std::string reference = std::to_string(next_order_ref_++);
    CThostFtdcInputOrderField request{};
    set_field(request.BrokerID, config_.broker_id);
    set_field(request.InvestorID, config_.user_id);
    set_field(request.UserID, config_.user_id);
    set_field(request.InstrumentID, intent.instrument_id);
    set_field(request.ExchangeID, config_.exchange_id);
    set_field(request.OrderRef, reference);
    request.OrderPriceType = openctp_detail::ctp_order_price_type(intent.price_type, intent.side);
    request.Direction = intent.side == Side::Buy ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell;
    request.CombOffsetFlag[0] = offset;
    request.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    request.LimitPrice = intent.price_type == OrderPriceType::Counterparty ? 0.0 : price;
    request.VolumeTotalOriginal = static_cast<int>(intent.quantity);
    request.TimeCondition = time_condition;
    request.VolumeCondition = THOST_FTDC_VC_AV;
    request.MinVolume = 1;
    request.ContingentCondition = THOST_FTDC_CC_Immediately;
    request.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    request.IsAutoSuspend = 0;
    request.UserForceClose = 0;

    TrackedOrder tracked;
    tracked.intent = intent;
    tracked.intent.binding = BrokerBinding{config_.broker_id, config_.user_id, trading_day_, reference,
                                           config_.exchange_id, "", front_id_, session_id_};
    tracked.reference = reference;
    orders_.emplace(intent.order_id, tracked);
    references_.emplace(reference, intent.order_id);
    const int result = api_->ReqOrderInsert(&request, ++request_id_);
    if (result != 0) {
      last_error_ = "order_insert_request:" + std::to_string(result);
      return false;
    }
    ++external_new_count_;
    return true;
  }

  bool send_cancel(const CancelOrderIntent& intent) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = orders_.find(intent.order_id);
    if (stage_ != Stage::Ready || found == orders_.end() || found->second.cancel_sent ||
        found->second.terminal) {
      return false;
    }
    TrackedOrder& tracked = found->second;
    const BrokerBinding binding = intent.binding.order_ref.empty() ? tracked.intent.binding
                                                                   : intent.binding;
    if (binding.order_ref.empty() || binding.order_ref != tracked.reference ||
        binding.front_id != tracked.intent.binding.front_id ||
        binding.session_id != tracked.intent.binding.session_id ||
        (!tracked.order_sys_id.empty() && !binding.order_sys_id.empty() &&
         binding.order_sys_id != tracked.order_sys_id)) {
      return false;
    }
    CThostFtdcInputOrderActionField request{};
    set_field(request.BrokerID, binding.broker_id);
    set_field(request.InvestorID, binding.investor_id);
    set_field(request.UserID, config_.user_id);
    set_field(request.InstrumentID, tracked.intent.instrument_id);
    set_field(request.ExchangeID, binding.exchange_id);
    set_field(request.OrderRef, binding.order_ref);
    set_field(request.OrderSysID, binding.order_sys_id);
    request.FrontID = binding.front_id;
    request.SessionID = binding.session_id;
    request.ActionFlag = THOST_FTDC_AF_Delete;
    request.LimitPrice = 0;
    request.VolumeChange = 0;
    request.OrderActionRef = ++action_ref_;

    const int result = api_->ReqOrderAction(&request, ++request_id_);
    tracked.cancel_sent = true;
    if (result != 0) {
      last_error_ = "order_action_request:" + std::to_string(result);
      return false;
    }
    ++external_cancel_count_;
    return true;
  }

  void set_report_handler(ReportHandler handler) {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    handler_ = std::move(handler);
  }

  std::size_t external_new_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return external_new_count_;
  }

  std::size_t external_cancel_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return external_cancel_count_;
  }

  TimeNs first_order_callback_ns(const std::string& order_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = orders_.find(order_id);
    return found == orders_.end() ? 0 : found->second.first_callback_ns;
  }

  std::optional<BrokerBinding> order_binding(const std::string& order_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = orders_.find(order_id);
    if (found == orders_.end()) return std::nullopt;
    BrokerBinding binding = found->second.intent.binding;
    binding.order_sys_id = found->second.order_sys_id;
    return binding;
  }

  std::optional<OpenCtpOrderQuery> query_order_status(const std::string& order_id) {
    CThostFtdcQryOrderField order_request{};
    int order_request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = orders_.find(order_id);
      if (stage_ != Stage::Ready || found == orders_.end() || query_) {
        return std::nullopt;
      }
      const TrackedOrder& tracked = found->second;
      set_field(order_request.BrokerID, config_.broker_id);
      set_field(order_request.InvestorID, config_.user_id);
      set_field(order_request.ExchangeID, config_.exchange_id);
      set_field(order_request.OrderSysID, tracked.order_sys_id);
      set_field(order_request.InstrumentID, tracked.intent.instrument_id);
      query_ = std::make_unique<QueryState>();
      query_->order_id = order_id;
      query_->order_request_id = ++request_id_;
      order_request_id = query_->order_request_id;
    }
    const int order_result = api_->ReqQryOrder(&order_request, order_request_id);
    if (order_result != 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      last_error_ = "order_query_request:" + std::to_string(order_result);
      query_.reset();
      return std::nullopt;
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (!cv_.wait_for(lock, std::chrono::milliseconds(config_.timeout_ms), [this] {
            return query_ && query_->order_done;
          })) {
        last_error_ = "order_query_timeout";
        query_.reset();
        return std::nullopt;
      }
      if (!query_->result.error.empty()) {
        OpenCtpOrderQuery result = query_->result;
        query_.reset();
        return result;
      }
    }

    // CTP query interfaces are flow-limited; do not issue the trade query immediately.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CThostFtdcQryTradeField trade_request{};
    int trade_request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = orders_.find(order_id);
      if (stage_ != Stage::Ready || found == orders_.end() || !query_) {
        return std::nullopt;
      }
      set_field(trade_request.BrokerID, config_.broker_id);
      set_field(trade_request.InvestorID, config_.user_id);
      set_field(trade_request.ExchangeID, config_.exchange_id);
      set_field(trade_request.InstrumentID, found->second.intent.instrument_id);
      query_->trade_request_id = ++request_id_;
      trade_request_id = query_->trade_request_id;
    }
    const int trade_result = api_->ReqQryTrade(&trade_request, trade_request_id);
    if (trade_result != 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      last_error_ = "trade_query_request:" + std::to_string(trade_result);
      query_.reset();
      return std::nullopt;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(config_.timeout_ms), [this] {
          return query_ && query_->trade_done;
        })) {
      last_error_ = "trade_query_timeout";
      query_.reset();
      return std::nullopt;
    }
    OpenCtpOrderQuery result = query_->result;
    query_.reset();
    return result;
  }

  BrokerSnapshot query_snapshot() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stage_ != Stage::Ready || query_) {
        BrokerSnapshot unavailable;
        unavailable.error = stage_ != Stage::Ready ? "gateway is not ready" : "another query is active";
        return unavailable;
      }
      query_ = std::make_unique<QueryState>();
      query_->mode = QueryMode::Snapshot;
      query_->snapshot.generation = ++snapshot_generation_;
      query_->snapshot.trading_day = trading_day_;
    }

    for (SnapshotKind kind : {SnapshotKind::Instruments, SnapshotKind::Margin, SnapshotKind::Fee,
                              SnapshotKind::Funds, SnapshotKind::Positions, SnapshotKind::Orders,
                              SnapshotKind::Trades}) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1100));
      if (!run_snapshot_query(kind)) {
        break;
      }
    }

    BrokerSnapshot result;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (query_ && query_->snapshot.complete() && query_->snapshot.error.empty()) {
        finalize_snapshot(*query_);
      }
      if (query_) {
        result = std::move(query_->snapshot);
        query_.reset();
      }
      if (!result.complete() && result.error.empty()) {
        result.error = "snapshot query incomplete";
      }
      if (!result.complete()) {
        last_error_ = result.error;
      }
    }
    return result;
  }

  OpenOrderQueryResult query_open_orders() {
    BrokerSnapshot snapshot = query_snapshot();
    OpenOrderQueryResult result;
    result.status = snapshot.orders_status;
    result.error = snapshot.error;
    for (const BrokerOrder& order : snapshot.orders) {
      if (active(order.status)) {
        result.orders.push_back(order);
      }
    }
    return result;
  }

  std::string last_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
  }

 private:
  enum class Stage { Created, WaitingFront, Authenticating, LoggingIn, Confirming, Ready, Failed, Closed };
  enum class QueryMode { OrderStatus, Snapshot };
  enum class SnapshotKind { Instruments, Margin, Fee, Funds, Positions, Orders, Trades };

  struct TrackedOrder {
    NewOrderIntent intent;
    std::string reference;
    std::string order_sys_id;
    Quantity cumulative{0};
    TimeNs first_callback_ns{0};
    bool cancel_sent{false};
    bool terminal{false};
    bool canceled{false};
  };

  struct QueryState {
    QueryMode mode{QueryMode::OrderStatus};
    std::string order_id;
    int order_request_id{0};
    int trade_request_id{0};
    bool order_done{false};
    bool trade_done{false};
    OpenCtpOrderQuery result;
    SnapshotKind snapshot_kind{SnapshotKind::Instruments};
    int snapshot_request_id{0};
    bool snapshot_done{false};
    BrokerSnapshot snapshot;
    std::vector<CThostFtdcInstrumentField> instruments;
    std::vector<CThostFtdcInstrumentMarginRateField> margins;
    std::vector<CThostFtdcInstrumentCommissionRateField> commissions;
    std::vector<CThostFtdcTradingAccountField> accounts;
    std::vector<CThostFtdcInvestorPositionField> positions;
    std::vector<CThostFtdcOrderField> raw_orders;
    std::vector<CThostFtdcTradeField> raw_trades;
    std::set<std::string, std::less<>> margin_seen;
    std::set<std::string, std::less<>> fee_seen;
  };

  static const char* snapshot_name(SnapshotKind kind) {
    switch (kind) {
      case SnapshotKind::Instruments: return "instruments";
      case SnapshotKind::Margin: return "margin";
      case SnapshotKind::Fee: return "fee";
      case SnapshotKind::Funds: return "funds";
      case SnapshotKind::Positions: return "positions";
      case SnapshotKind::Orders: return "orders";
      case SnapshotKind::Trades: return "trades";
    }
    return "unknown";
  }

  static QueryStatus& snapshot_status(BrokerSnapshot& snapshot, SnapshotKind kind) {
    switch (kind) {
      case SnapshotKind::Instruments: return snapshot.instruments_status;
      case SnapshotKind::Margin: return snapshot.margin_status;
      case SnapshotKind::Fee: return snapshot.fee_status;
      case SnapshotKind::Funds: return snapshot.funds_status;
      case SnapshotKind::Positions: return snapshot.positions_status;
      case SnapshotKind::Orders: return snapshot.orders_status;
      case SnapshotKind::Trades: return snapshot.trades_status;
    }
    return snapshot.instruments_status;
  }

  template <typename T>
  void record_snapshot(SnapshotKind kind, const T* value, CThostFtdcRspInfoField* response,
                       int request_id, bool is_last, std::vector<T> QueryState::* member) {
    if (!query_ || query_->mode != QueryMode::Snapshot || query_->snapshot_kind != kind ||
        query_->snapshot_request_id != request_id || query_->snapshot_done) {
      return;
    }
    if (error_response(response)) {
      snapshot_status(query_->snapshot, kind) = QueryStatus::Failed;
      query_->snapshot.error = std::string(snapshot_name(kind)) + "_query_response:" +
                               std::to_string(response->ErrorID);
      query_->snapshot_done = true;
    } else {
      if (value != nullptr) {
        (query_.get()->*member).push_back(*value);
      }
      if (is_last) {
        snapshot_status(query_->snapshot, kind) = QueryStatus::Complete;
        query_->snapshot_done = true;
      }
    }
  }

  template <typename T>
  void on_snapshot(SnapshotKind kind, const T* value, CThostFtdcRspInfoField* response,
                   int request_id, bool is_last, std::vector<T> QueryState::* member) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      record_snapshot(kind, value, response, request_id, is_last, member);
    }
    cv_.notify_all();
  }

  bool snapshot_order_callback(CThostFtdcOrderField* order, CThostFtdcRspInfoField* response,
                               int request_id, bool is_last) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!query_ || query_->mode != QueryMode::Snapshot) {
        return false;
      }
      record_snapshot(SnapshotKind::Orders, order, response, request_id, is_last,
                      &QueryState::raw_orders);
    }
    cv_.notify_all();
    return true;
  }

  bool snapshot_trade_callback(CThostFtdcTradeField* trade, CThostFtdcRspInfoField* response,
                               int request_id, bool is_last) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!query_ || query_->mode != QueryMode::Snapshot) {
        return false;
      }
      record_snapshot(SnapshotKind::Trades, trade, response, request_id, is_last,
                      &QueryState::raw_trades);
    }
    cv_.notify_all();
    return true;
  }

  bool run_snapshot_query(SnapshotKind kind) {
    int request_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!query_ || query_->mode != QueryMode::Snapshot || stage_ != Stage::Ready) {
        return false;
      }
      query_->snapshot_kind = kind;
      query_->snapshot_done = false;
      query_->snapshot_request_id = ++request_id_;
      request_id = query_->snapshot_request_id;
    }

    int result = -1;
    switch (kind) {
      case SnapshotKind::Instruments: {
        CThostFtdcQryInstrumentField request{};
        if (!config_.instrument_id.empty()) {
          set_field(request.InstrumentID, config_.instrument_id);
        }
        result = api_->ReqQryInstrument(&request, request_id);
        break;
      }
      case SnapshotKind::Margin: {
        CThostFtdcQryInstrumentMarginRateField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        if (!config_.instrument_id.empty()) {
          set_field(request.InstrumentID, config_.instrument_id);
        }
        request.HedgeFlag = THOST_FTDC_HF_Speculation;
        result = api_->ReqQryInstrumentMarginRate(&request, request_id);
        break;
      }
      case SnapshotKind::Fee: {
        CThostFtdcQryInstrumentCommissionRateField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        if (!config_.instrument_id.empty()) {
          set_field(request.InstrumentID, config_.instrument_id);
        }
        result = api_->ReqQryInstrumentCommissionRate(&request, request_id);
        break;
      }
      case SnapshotKind::Funds: {
        CThostFtdcQryTradingAccountField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        result = api_->ReqQryTradingAccount(&request, request_id);
        break;
      }
      case SnapshotKind::Positions: {
        CThostFtdcQryInvestorPositionField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        result = api_->ReqQryInvestorPosition(&request, request_id);
        break;
      }
      case SnapshotKind::Orders: {
        CThostFtdcQryOrderField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        result = api_->ReqQryOrder(&request, request_id);
        break;
      }
      case SnapshotKind::Trades: {
        CThostFtdcQryTradeField request{};
        set_field(request.BrokerID, config_.broker_id);
        set_field(request.InvestorID, config_.user_id);
        result = api_->ReqQryTrade(&request, request_id);
        break;
      }
    }
    if (result != 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (query_ && query_->snapshot_request_id == request_id) {
        snapshot_status(query_->snapshot, kind) = QueryStatus::Failed;
        query_->snapshot.error = std::string(snapshot_name(kind)) + "_query_request:" +
                                 std::to_string(result);
        query_->snapshot_done = true;
      }
      return false;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(config_.timeout_ms), [this, request_id] {
          return query_ && query_->snapshot_request_id == request_id && query_->snapshot_done;
        })) {
      if (query_ && query_->snapshot_request_id == request_id) {
        snapshot_status(query_->snapshot, kind) = QueryStatus::Failed;
        query_->snapshot.error = std::string(snapshot_name(kind)) + "_query_timeout";
      }
      return false;
    }
    return query_ && snapshot_status(query_->snapshot, kind) == QueryStatus::Complete;
  }

  static std::string order_reference_key(const char* trading_day, const char* exchange,
                                         const char* order_ref, const char* order_sys_id,
                                         int front_id, int session_id) {
    const std::string prefix = std::string(trading_day) + ":" + exchange + ":";
    if (order_sys_id != nullptr && order_sys_id[0] != '\0') {
      return prefix + "S:" + order_sys_id;
    }
    return prefix + "R:" + std::to_string(front_id) + ":" + std::to_string(session_id) + ":" +
           order_ref;
  }

  std::string external_order_id(const CThostFtdcOrderField& order) const {
    std::string suffix;
    if (order.OrderSysID[0] != '\0') {
      suffix = order.OrderSysID;
    } else {
      suffix = std::to_string(order.FrontID) + ":" + std::to_string(order.SessionID) + ":" +
               order.OrderRef;
    }
    return "ctp-order:" + std::string(order.TradingDay) + ":" + order.ExchangeID + ":" + suffix;
  }

  std::string snapshot_order_id(const CThostFtdcOrderField& order) const {
    std::string external = external_order_id(order);
    if (orders_.contains(external)) {
      return external;
    }
    const auto reference = references_.find(order.OrderRef);
    if (reference != references_.end()) {
      const auto tracked = orders_.find(reference->second);
      if (tracked != orders_.end() && tracked->second.reference == order.OrderRef &&
          std::string_view(tracked->second.intent.binding.trading_day) == order.TradingDay &&
          std::string_view(tracked->second.intent.binding.exchange_id) == order.ExchangeID &&
          tracked->second.intent.binding.front_id == order.FrontID &&
          tracked->second.intent.binding.session_id == order.SessionID &&
          (tracked->second.order_sys_id.empty() ||
           std::string_view(tracked->second.order_sys_id) == order.OrderSysID)) {
        return reference->second;
      }
    }
    return external;
  }

  void finalize_snapshot(QueryState& query) {
    BrokerSnapshot& snapshot = query.snapshot;
    const auto fail = [&snapshot](SnapshotKind kind, const std::string& error) {
      snapshot_status(snapshot, kind) = QueryStatus::Failed;
      snapshot.error = error;
    };
    std::map<std::string, Instrument, std::less<>> instruments;
    for (const auto& raw : query.instruments) {
      auto instrument = openctp_detail::translate_instrument(raw);
      if (!instrument || !instruments.emplace(instrument->id, *instrument).second) {
        fail(SnapshotKind::Instruments, "invalid or duplicate instrument snapshot");
        return;
      }
    }
    for (const auto& raw : query.margins) {
      if (std::string_view(raw.BrokerID) != config_.broker_id ||
          std::string_view(raw.InvestorID) != config_.user_id) {
        continue;
      }
      const auto instrument = instruments.find(raw.InstrumentID);
      if (instrument == instruments.end() || !query.margin_seen.insert(raw.InstrumentID).second ||
          !openctp_detail::apply_margin_rate(instrument->second, raw)) {
        fail(SnapshotKind::Margin, "invalid or duplicate margin snapshot");
        return;
      }
    }
    for (const auto& raw : query.commissions) {
      if (std::string_view(raw.BrokerID) != config_.broker_id ||
          std::string_view(raw.InvestorID) != config_.user_id) {
        continue;
      }
      const auto instrument = instruments.find(raw.InstrumentID);
      if (instrument == instruments.end() || !query.fee_seen.insert(raw.InstrumentID).second ||
          !openctp_detail::apply_commission_rate(instrument->second, raw)) {
        fail(SnapshotKind::Fee, "invalid, duplicate or unsupported commission snapshot");
        return;
      }
    }
    if (!config_.instrument_id.empty() &&
        (!instruments.contains(config_.instrument_id) ||
         !query.margin_seen.contains(config_.instrument_id) ||
         !query.fee_seen.contains(config_.instrument_id))) {
      fail(SnapshotKind::Instruments, "required instrument, margin or fee is missing");
      return;
    }
    snapshot.instruments.clear();
    for (const auto& [id, instrument] : instruments) {
      (void)id;
      snapshot.instruments.push_back(instrument);
    }

    if (query.accounts.size() != 1) {
      fail(SnapshotKind::Funds, "trading account is missing or ambiguous");
      return;
    }
    if (std::string_view(query.accounts.front().BrokerID) != config_.broker_id ||
        std::string_view(query.accounts.front().AccountID) != config_.user_id) {
      fail(SnapshotKind::Funds, "trading account identity mismatch");
      return;
    }
    if (!openctp_detail::available_from_ctp(query.accounts.front().Available, snapshot.account.cash)) {
      fail(SnapshotKind::Funds, "invalid trading account available");
      return;
    }
    snapshot.trading_day = query.accounts.front().TradingDay;
    for (const auto& raw : query.positions) {
      if (std::string_view(raw.BrokerID) != config_.broker_id ||
          std::string_view(raw.InvestorID) != config_.user_id) {
        continue;
      }
      if (!openctp_detail::apply_position(snapshot.account, raw)) {
        fail(SnapshotKind::Positions, "invalid or unsupported investor position");
        return;
      }
    }

    std::map<std::string, BrokerOrder, std::less<>> orders_by_ref;
    std::set<std::string, std::less<>> order_ids;
    for (const auto& raw : query.raw_orders) {
      if (std::string_view(raw.BrokerID) != config_.broker_id ||
          std::string_view(raw.InvestorID) != config_.user_id) {
        continue;
      }
      const std::string order_id = snapshot_order_id(raw);
      const auto instrument = instruments.find(raw.InstrumentID);
      if (instrument == instruments.end()) {
        fail(SnapshotKind::Orders, "order references an unknown instrument");
        return;
      }
      auto order = openctp_detail::translate_broker_order(raw, order_id, instrument->second.tick_size);
      if (!order) {
        fail(SnapshotKind::Orders, "unsupported broker order fields");
        return;
      }
      if (!order_ids.insert(order_id).second) {
        fail(SnapshotKind::Orders, "duplicate broker order identity");
        return;
      }
      if (orders_by_ref.contains(order_reference_key(raw.TradingDay, raw.ExchangeID, raw.OrderRef,
                                                      raw.OrderSysID, raw.FrontID, raw.SessionID))) {
        fail(SnapshotKind::Orders, "duplicate broker order reference");
        return;
      }
      auto tracked = orders_.find(order_id);
      if (tracked == orders_.end()) {
        TrackedOrder adopted;
        adopted.intent = order->intent;
        adopted.reference = raw.OrderRef;
        adopted.order_sys_id = raw.OrderSysID;
        adopted.cumulative = raw.VolumeTraded;
        adopted.terminal = terminal(order->status);
        orders_.emplace(order_id, adopted);
        if (active(order->status)) {
          const auto inserted = references_.emplace(raw.OrderRef, order_id);
          if (!inserted.second && inserted.first->second != order_id) {
            fail(SnapshotKind::Orders, "ambiguous broker OrderRef");
            return;
          }
        }
      } else {
        if (tracked->second.reference != raw.OrderRef) {
          fail(SnapshotKind::Orders, "local and broker OrderRef conflict");
          return;
        }
        order->intent.command_id = tracked->second.intent.command_id;
        order->intent.owner_id = tracked->second.intent.owner_id;
        order->intent.account_id = tracked->second.intent.account_id;
        order->intent.strategy_id = tracked->second.intent.strategy_id;
        order->intent.market_instrument_id = tracked->second.intent.market_instrument_id;
        tracked->second.order_sys_id = raw.OrderSysID;
        tracked->second.intent.binding = order->intent.binding;
      }
      orders_by_ref.emplace(order_reference_key(raw.TradingDay, raw.ExchangeID, raw.OrderRef,
                                                 raw.OrderSysID, raw.FrontID, raw.SessionID),
                            *order);
      snapshot.orders.push_back(std::move(*order));
    }

    std::set<std::string, std::less<>> trade_ids;
    const TimeNs received = event_now_ns();
    for (const auto& raw : query.raw_trades) {
      if (std::string_view(raw.BrokerID) != config_.broker_id ||
          std::string_view(raw.InvestorID) != config_.user_id) {
        continue;
      }
      const auto order = orders_by_ref.find(order_reference_key(
          raw.TradingDay, raw.ExchangeID, raw.OrderRef, raw.OrderSysID, 0, 0));
      const auto instrument = instruments.find(raw.InstrumentID);
      if (order == orders_by_ref.end() || instrument == instruments.end()) {
        fail(SnapshotKind::Trades, "trade references an unknown order or instrument");
        return;
      }
      auto trade = openctp_detail::translate_broker_trade(raw, order->second.intent.order_id,
                                                          instrument->second.tick_size, received);
      if (!trade || !trade_ids.insert(trade->trade_id).second ||
          trade->instrument_id != order->second.intent.instrument_id ||
          trade->side != order->second.intent.side || trade->offset != order->second.intent.offset) {
        fail(SnapshotKind::Trades, "invalid, duplicate or inconsistent broker trade");
        return;
      }
      trade->owner_id = order->second.intent.owner_id;
      trade->account_id = order->second.intent.account_id;
      trade->strategy_id = order->second.intent.strategy_id;
      snapshot.trades.push_back(std::move(*trade));
    }
  }

  void emit(const ExecutionReport& report) {
    ReportHandler handler;
    {
      std::lock_guard<std::mutex> lock(handler_mutex_);
      handler = handler_;
    }
    if (handler) {
      handler(report);
    }
  }

  void fail(std::string error) {
    bool was_ready = false;
    int session_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      was_ready = stage_ == Stage::Ready;
      session_id = session_id_;
      if (query_) {
        query_->result.error = error;
        query_->order_done = true;
        query_->trade_done = true;
        if (query_->mode == QueryMode::Snapshot) {
          query_->snapshot.error = error;
          snapshot_status(query_->snapshot, query_->snapshot_kind) = QueryStatus::Failed;
          query_->snapshot_done = true;
        }
      }
      stage_ = Stage::Failed;
      last_error_ = std::move(error);
    }
    cv_.notify_all();
    if (was_ready) {
      ExecutionReport report;
      report.report_id = "ctp-session-failed:" + std::to_string(session_id) + ":" +
                         std::to_string(event_now_ns());
      report.type = ReportType::SessionDisconnected;
      report.timestamp_ns = event_now_ns();
      emit(report);
    }
  }

  void reject_order(const std::string& reference, const std::string& id, std::string error) {
    std::optional<ExecutionReport> report;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      last_error_ = std::move(error);
      const auto found = references_.find(reference);
      if (stopped_ || found == references_.end()) {
        return;
      }
      TrackedOrder& tracked = orders_.at(found->second);
      if (tracked.terminal || tracked.cumulative != 0) {
        return;
      }
      tracked.terminal = true;
      report.emplace();
      report->report_id = "ctp-" + id;
      report->order_id = found->second;
      report->type = ReportType::Rejected;
      report->leaves_quantity = tracked.intent.quantity;
      report->timestamp_ns = event_now_ns();
      if (tracked.first_callback_ns == 0) {
        tracked.first_callback_ns = report->timestamp_ns;
      }
    }
    emit(*report);
  }

  void reject_cancel(const std::string& reference, const std::string& id, std::string error) {
    std::optional<ExecutionReport> report;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      last_error_ = std::move(error);
      const auto found = references_.find(reference);
      if (stopped_ || found == references_.end()) {
        return;
      }
      TrackedOrder& tracked = orders_.at(found->second);
      if (tracked.terminal) {
        return;
      }
      report.emplace();
      report->report_id = "ctp-" + id;
      report->order_id = found->second;
      report->type = ReportType::CancelRejected;
      report->cumulative_quantity = tracked.cumulative;
      report->leaves_quantity = tracked.intent.quantity - tracked.cumulative;
      report->timestamp_ns = event_now_ns();
    }
    emit(*report);
  }

  OpenCtpConfig config_;
  CThostFtdcTraderApi* api_{nullptr};
  mutable std::mutex mutex_;
  mutable std::mutex handler_mutex_;
  std::condition_variable cv_;
  ReportHandler handler_;
  Stage stage_{Stage::Created};
  bool stopped_{false};
  int front_id_{0};
  int session_id_{0};
  int request_id_{0};
  int action_ref_{0};
  std::int64_t next_order_ref_{1};
  std::string trading_day_;
  std::uint64_t snapshot_generation_{0};
  std::map<std::string, TrackedOrder, std::less<>> orders_;
  std::map<std::string, std::string, std::less<>> references_;
  std::unique_ptr<QueryState> query_;
  std::size_t external_new_count_{0};
  std::size_t external_cancel_count_{0};
  std::string last_error_;
};

OpenCtpGateway::OpenCtpGateway(OpenCtpConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
OpenCtpGateway::~OpenCtpGateway() = default;
bool OpenCtpGateway::connect() { return impl_->connect(); }
void OpenCtpGateway::disconnect() { impl_->disconnect(); }
bool OpenCtpGateway::connected() const { return impl_->connected(); }
bool OpenCtpGateway::send_new(const NewOrderIntent& intent) { return impl_->send_new(intent); }
bool OpenCtpGateway::send_cancel(const CancelOrderIntent& intent) { return impl_->send_cancel(intent); }
OpenOrderQueryResult OpenCtpGateway::query_open_orders() { return impl_->query_open_orders(); }
BrokerSnapshot OpenCtpGateway::query_snapshot() { return impl_->query_snapshot(); }
void OpenCtpGateway::set_report_handler(ReportHandler handler) {
  impl_->set_report_handler(std::move(handler));
}
std::size_t OpenCtpGateway::external_new_count() const { return impl_->external_new_count(); }
std::size_t OpenCtpGateway::external_cancel_count() const { return impl_->external_cancel_count(); }
TimeNs OpenCtpGateway::first_order_callback_ns(const std::string& order_id) const {
  return impl_->first_order_callback_ns(order_id);
}
std::optional<BrokerBinding> OpenCtpGateway::order_binding(const std::string& order_id) const {
  return impl_->order_binding(order_id);
}
std::optional<OpenCtpOrderQuery> OpenCtpGateway::query_order_status(const std::string& order_id) {
  return impl_->query_order_status(order_id);
}
std::string OpenCtpGateway::last_error() const { return impl_->last_error(); }

}  // namespace oms
