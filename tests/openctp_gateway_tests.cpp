#include "test_common.h"

#include "oms/openctp_gateway.h"
#include "ThostFtdcTraderApi.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace {

CThostFtdcOrderField order(char status, char submit_status = THOST_FTDC_OSS_Accepted) {
  CThostFtdcOrderField field{};
  std::strcpy(field.BrokerID, "broker");
  std::strcpy(field.InvestorID, "investor");
  std::strcpy(field.InstrumentID, "rb2705");
  std::strcpy(field.OrderRef, "42");
  std::strcpy(field.OrderSysID, "100");
  std::strcpy(field.ExchangeID, "SHFE");
  std::strcpy(field.TradingDay, "20261127");
  field.OrderStatus = status;
  field.OrderSubmitStatus = submit_status;
  field.Direction = THOST_FTDC_D_Buy;
  field.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
  field.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
  field.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
  field.TimeCondition = THOST_FTDC_TC_GFD;
  field.FrontID = 9;
  field.SessionID = 10;
  field.VolumeTotalOriginal = 3;
  field.VolumeTraded = 0;
  field.VolumeTotal = 3;
  field.NotifySequence = 7;
  field.LimitPrice = 2856;
  return field;
}

void test_price_conversion() {
  double converted = 0;
  CHECK(oms::openctp_detail::price_to_ctp(2856, 1, converted));
  CHECK(converted == 2856.0);
  CHECK(oms::openctp_detail::price_to_ctp(10, 10, converted));
  CHECK(converted == 10.0);
  CHECK(!oms::openctp_detail::price_to_ctp(0, 1, converted));
  CHECK(!oms::openctp_detail::price_to_ctp(-1, 1, converted));
  CHECK(!oms::openctp_detail::price_to_ctp(11, 10, converted));
  CHECK(!oms::openctp_detail::price_to_ctp(10, 0, converted));
  CHECK(!oms::openctp_detail::price_to_ctp((oms::Price{1} << 53) + 1, 1, converted));

  oms::Price integer = 0;
  CHECK(oms::openctp_detail::price_from_ctp(2856.0, 1, integer));
  CHECK(integer == 2856);
  CHECK(oms::openctp_detail::price_from_ctp(10.0, 10, integer));
  CHECK(integer == 10);
  CHECK(!oms::openctp_detail::price_from_ctp(0.1, 10, integer));
  CHECK(!oms::openctp_detail::price_from_ctp(std::numeric_limits<double>::quiet_NaN(), 1, integer));
  CHECK(!oms::openctp_detail::price_from_ctp(std::numeric_limits<double>::infinity(), 1, integer));
  CHECK(!oms::openctp_detail::price_from_ctp(-1.0, 1, integer));
  CHECK(!oms::openctp_detail::price_from_ctp(1.25, 10, integer));
}

void test_price_type_mapping() {
  CHECK(oms::openctp_detail::ctp_order_price_type(oms::OpenCtpPriceType::Limit, oms::Side::Buy) ==
        THOST_FTDC_OPT_LimitPrice);
  CHECK(oms::openctp_detail::ctp_order_price_type(oms::OpenCtpPriceType::Limit, oms::Side::Sell) ==
        THOST_FTDC_OPT_LimitPrice);
  CHECK(oms::openctp_detail::ctp_order_price_type(oms::OpenCtpPriceType::Counterparty,
                                                  oms::Side::Buy) == THOST_FTDC_OPT_AskPrice1);
  CHECK(oms::openctp_detail::ctp_order_price_type(oms::OpenCtpPriceType::Counterparty,
                                                  oms::Side::Sell) == THOST_FTDC_OPT_BidPrice1);
}

void test_snapshot_mapping() {
  std::int64_t integer = 0;
  CHECK(oms::openctp_detail::integer_from_ctp(1000000.0, integer));
  CHECK(integer == 1000000);
  CHECK(!oms::openctp_detail::integer_from_ctp(1000000.4, integer));
  CHECK(oms::openctp_detail::available_from_ctp(9997882.4, integer));
  CHECK(integer == 9997882);
  CHECK(oms::openctp_detail::available_from_ctp(9997881.9999999, integer));
  CHECK(integer == 9997882);
  CHECK(oms::openctp_detail::available_from_ctp(-0.4, integer));
  CHECK(integer == -1);
  CHECK(!oms::openctp_detail::available_from_ctp(
      std::numeric_limits<double>::quiet_NaN(), integer));
  CHECK(oms::openctp_detail::ratio_from_ctp(0.0001, 1000000, integer));
  CHECK(integer == 100);
  CHECK(!oms::openctp_detail::ratio_from_ctp(-0.1, 1000000, integer));
  CHECK(!oms::openctp_detail::ratio_from_ctp(0.0000001, 1000000, integer));

  CThostFtdcInstrumentField contract{};
  std::strcpy(contract.InstrumentID, "rb2705");
  contract.VolumeMultiple = 10;
  contract.PriceTick = 1.0;
  auto instrument = oms::openctp_detail::translate_instrument(contract);
  CHECK(instrument.has_value());
  CHECK(instrument && instrument->tick_size == 1 && instrument->volume_multiple == 10);
  contract.PriceTick = 0.5;
  CHECK(!oms::openctp_detail::translate_instrument(contract).has_value());

  CThostFtdcInstrumentMarginRateField margin{};
  std::strcpy(margin.InstrumentID, "rb2705");
  margin.HedgeFlag = THOST_FTDC_HF_Speculation;
  margin.LongMarginRatioByMoney = 0.1;
  margin.ShortMarginRatioByMoney = 0.12;
  CHECK(oms::openctp_detail::apply_margin_rate(*instrument, margin));
  CHECK(instrument->long_margin_rate == 100000 && instrument->short_margin_rate == 120000);
  margin.LongMarginRatioByVolume = 100;
  CHECK(!oms::openctp_detail::apply_margin_rate(*instrument, margin));
  margin.LongMarginRatioByVolume = 0;

  CThostFtdcInstrumentCommissionRateField commission{};
  std::strcpy(commission.InstrumentID, "rb2705");
  commission.OpenRatioByVolume = 1;
  commission.CloseRatioByVolume = 2;
  commission.CloseTodayRatioByVolume = 3;
  commission.OpenRatioByMoney = 0.0001;
  commission.CloseRatioByMoney = 0.0002;
  commission.CloseTodayRatioByMoney = 0.0003;
  CHECK(oms::openctp_detail::apply_commission_rate(*instrument, commission));
  CHECK(instrument->open_fee == 1 && instrument->close_yesterday_fee == 2 &&
        instrument->close_today_fee == 3);
  CHECK(instrument->open_fee_rate == 100 && instrument->close_yesterday_fee_rate == 200 &&
        instrument->close_today_fee_rate == 300);

  oms::Account account;
  CThostFtdcInvestorPositionField position{};
  std::strcpy(position.InstrumentID, "rb2705");
  position.PosiDirection = THOST_FTDC_PD_Long;
  position.Position = 5;
  position.YdPosition = 3;
  position.TodayPosition = 2;
  CHECK(oms::openctp_detail::apply_position(account, position));
  CHECK(account.positions.at("rb2705").long_today.quantity == 2);
  CHECK(account.positions.at("rb2705").long_yesterday.quantity == 3);
  position.PosiDirection = THOST_FTDC_PD_Short;
  position.Position = 4;
  position.YdPosition = 1;
  position.TodayPosition = 3;
  CHECK(oms::openctp_detail::apply_position(account, position));
  CHECK(account.positions.at("rb2705").short_today.quantity == 3);
  CHECK(account.positions.at("rb2705").short_yesterday.quantity == 1);
  position.Position = 9;
  CHECK(!oms::openctp_detail::apply_position(account, position));

  auto field = order(THOST_FTDC_OST_PartTradedQueueing);
  field.VolumeTraded = 1;
  field.VolumeTotal = 2;
  const auto broker = oms::openctp_detail::translate_broker_order(field, "order-1", 1);
  CHECK(broker.has_value());
  CHECK(broker && broker->status == oms::OrderStatus::PartiallyFilled);
  CHECK(broker && broker->intent.offset == oms::Offset::Open);
  CHECK(broker && broker->intent.time_in_force == oms::TimeInForce::GFD);
  CHECK(broker && broker->intent.price == 2856 && broker->intent.quantity == 3);
  CHECK(broker && broker->intent.binding.front_id == 9 && broker->intent.binding.session_id == 10);
  CHECK(broker && broker->intent.binding.order_ref == "42" &&
        broker->intent.binding.order_sys_id == "100");
  field.Direction = THOST_FTDC_D_Sell;
  field.CombOffsetFlag[0] = THOST_FTDC_OF_CloseToday;
  field.TimeCondition = THOST_FTDC_TC_IOC;
  const auto close = oms::openctp_detail::translate_broker_order(field, "order-2", 1);
  CHECK(close && close->intent.side == oms::Side::Sell &&
        close->intent.offset == oms::Offset::CloseToday &&
        close->intent.time_in_force == oms::TimeInForce::IOC);
  auto echoed_counterparty = order(THOST_FTDC_OST_NoTradeQueueing);
  echoed_counterparty.LimitPrice = 0;
  const auto observed = oms::openctp_detail::translate_broker_order(
      echoed_counterparty, "external-counterparty", 1);
  CHECK(observed && observed->intent.price == 0 &&
        observed->status == oms::OrderStatus::Accepted);
  field.CombOffsetFlag[0] = THOST_FTDC_OF_Close;
  CHECK(!oms::openctp_detail::translate_broker_order(field, "order-3", 1).has_value());
  field.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
  field.VolumeTotal = 3;
  CHECK(!oms::openctp_detail::translate_broker_order(field, "order-4", 1).has_value());

  CHECK(oms::openctp_detail::ctp_offset(oms::Offset::CloseYesterday) == THOST_FTDC_OF_CloseYesterday);
  CHECK(oms::openctp_detail::ctp_offset(oms::Offset::Close) == '\0');
  CHECK(oms::openctp_detail::ctp_time_condition(oms::TimeInForce::IOC) == THOST_FTDC_TC_IOC);
}

void test_order_mapping() {
  auto field = order(THOST_FTDC_OST_NoTradeQueueing);
  const auto accepted = oms::openctp_detail::translate_order(field, "order-1", 1234);
  CHECK(accepted.has_value());
  if (accepted) {
    CHECK(accepted->type == oms::ReportType::Accepted);
    CHECK(accepted->order_id == "order-1");
    CHECK(accepted->report_id == "ctp-order:42:7:3");
    CHECK(accepted->leaves_quantity == 3);
    CHECK(accepted->timestamp_ns == 1234);
  }

  field = order(THOST_FTDC_OST_Unknown, THOST_FTDC_OSS_InsertRejected);
  const auto rejected = oms::openctp_detail::translate_order(field, "order-1", 1235);
  CHECK(rejected.has_value());
  CHECK(rejected && rejected->type == oms::ReportType::Rejected);

  field = order(THOST_FTDC_OST_Canceled, THOST_FTDC_OSS_CancelSubmitted);
  const auto canceled = oms::openctp_detail::translate_order(field, "order-1", 1236);
  CHECK(canceled.has_value());
  CHECK(canceled && canceled->type == oms::ReportType::Canceled);

  field = order(THOST_FTDC_OST_PartTradedNotQueueing);
  field.VolumeTraded = 1;
  field.VolumeTotal = 0;
  const auto partly_canceled = oms::openctp_detail::translate_order(field, "order-1", 1237);
  CHECK(partly_canceled.has_value());
  CHECK(partly_canceled && partly_canceled->type == oms::ReportType::Canceled);

  field = order(THOST_FTDC_OST_AllTraded);
  CHECK(!oms::openctp_detail::translate_order(field, "order-1", 1238).has_value());
  field = order(THOST_FTDC_OST_Unknown);
  CHECK(!oms::openctp_detail::translate_order(field, "order-1", 1239).has_value());

  field = order(THOST_FTDC_OST_NoTradeQueueing);
  field.NotifySequence = 8;
  const auto next = oms::openctp_detail::translate_order(field, "order-1", 1240);
  CHECK(next && accepted && next->report_id != accepted->report_id);
}

void test_trade_mapping() {
  CThostFtdcTradeField field{};
  std::strcpy(field.OrderRef, "42");
  std::strcpy(field.TradeID, "trade-1");
  std::strcpy(field.InstrumentID, "rb2705");
  std::strcpy(field.InvestorID, "investor");
  field.Direction = THOST_FTDC_D_Buy;
  field.OffsetFlag = THOST_FTDC_OF_Open;
  field.Volume = 1;
  field.Price = 2856.0;
  const auto execution =
      oms::openctp_detail::translate_trade(field, "order-1", 1, 1, 3, 2000);
  CHECK(execution.has_value());
  if (execution) {
    CHECK(execution->type == oms::ReportType::Trade);
    CHECK(execution->report_id == "ctp-trade:42:trade-1");
    CHECK(execution->last_quantity == 1);
    CHECK(execution->cumulative_quantity == 2);
    CHECK(execution->leaves_quantity == 1);
    CHECK(execution->last_price == 2856);
    CHECK(execution->timestamp_ns == 2000);
    CHECK(execution->trade_id == "trade-1");
  }
  const auto snapshot = oms::openctp_detail::translate_broker_trade(field, "order-1", 1, 2000);
  CHECK(snapshot && snapshot->trade_id == "trade-1" && snapshot->quantity == 1 &&
        snapshot->offset == oms::Offset::Open && snapshot->account_id == "investor");
  field.OffsetFlag = THOST_FTDC_OF_Close;
  CHECK(!oms::openctp_detail::translate_broker_trade(field, "order-1", 1, 2000).has_value());
  field.OffsetFlag = THOST_FTDC_OF_Open;
  CHECK(!oms::openctp_detail::translate_trade(field, "order-1", 1, 3, 3, 2001).has_value());
  field.Volume = 0;
  CHECK(!oms::openctp_detail::translate_trade(field, "order-1", 1, 0, 3, 2002).has_value());
  field.Volume = 1;
  field.Price = std::numeric_limits<double>::quiet_NaN();
  CHECK(!oms::openctp_detail::translate_trade(field, "order-1", 1, 0, 3, 2003).has_value());
}

void test_disconnected_gateway() {
  oms::OpenCtpConfig config;
  config.flow_path = "/unused";
  config.exchange_id = "SHFE";
  oms::OpenCtpGateway gateway(config);
  CHECK(!gateway.connected());
  CHECK(!gateway.send_new({"c1", "o1", "rb2705", oms::Side::Buy, 2856, 1}));
  CHECK(!gateway.send_cancel({"k1", "o1"}));
  CHECK(gateway.external_new_count() == 0);
  CHECK(gateway.external_cancel_count() == 0);
  CHECK(gateway.query_open_orders().empty());
  CHECK(!gateway.query_snapshot().complete());
  CHECK(!gateway.query_order_status("o1").has_value());
  CHECK(!gateway.order_binding("o1").has_value());
  gateway.disconnect();
  gateway.disconnect();
}

void test_risk_rejection_has_no_external_order() {
  oms::OpenCtpConfig config;
  config.flow_path = "/unused";
  config.exchange_id = "SHFE";
  oms::OpenCtpGateway gateway(config);
  oms::RiskConfig risk;
  risk.max_order_quantity = 10;
  risk.max_order_notional = 1000000;
  oms::Account account;
  account.cash = 1000000;
  oms::Oms oms(oms::RiskEngine({{"rb2705", {"rb2705", 1, 1, 2856, 1, 10000, 0}}}, risk),
               gateway, account);
  const auto result = oms.submit({"c1", "o1", "rb2705", oms::Side::Buy, 2856, 11, 1});
  CHECK(result.code == oms::ErrorCode::RiskRejected);
  CHECK(result.risk == oms::RiskReason::QuantityLimit);
  CHECK(gateway.external_new_count() == 0);
  CHECK(oms.find_order("o1") == nullptr);
}

}  // namespace

int main() {
  test_price_conversion();
  test_price_type_mapping();
  test_snapshot_mapping();
  test_order_mapping();
  test_trade_mapping();
  test_disconnected_gateway();
  test_risk_rejection_has_no_external_order();
  return finish("openctp_gateway_tests");
}
