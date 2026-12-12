#pragma once

#include "oms/gateway.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

struct CThostFtdcInstrumentField;
struct CThostFtdcInstrumentMarginRateField;
struct CThostFtdcInstrumentCommissionRateField;
struct CThostFtdcInvestorPositionField;
struct CThostFtdcOrderField;
struct CThostFtdcTradeField;

namespace oms {

enum class OpenCtpPriceType : std::uint8_t { Limit = 1, Counterparty = 2 };

struct OpenCtpConfig {
  std::string front_address;
  std::string broker_id;
  std::string user_id;
  std::string password;
  std::string app_id;
  std::string auth_code;
  std::string flow_path;
  std::string exchange_id;
  std::string instrument_id;
  Price price_tick{1};
  int timeout_ms{20000};
  OpenCtpPriceType price_type{OpenCtpPriceType::Limit};
};

struct OpenCtpOrderQuery {
  bool order_complete{false};
  bool trade_complete{false};
  bool order_found{false};
  std::string order_status;
  std::string order_price_type;
  Quantity volume_total_original{0};
  Quantity volume_traded{0};
  Quantity volume_total{0};
  std::size_t trade_count{0};
  Quantity trade_volume{0};
  Price last_trade_price{0};
  std::string error;
};

class OpenCtpGateway final : public TradeGateway {
 public:
  explicit OpenCtpGateway(OpenCtpConfig config);
  ~OpenCtpGateway() override;

  OpenCtpGateway(const OpenCtpGateway&) = delete;
  OpenCtpGateway& operator=(const OpenCtpGateway&) = delete;
  OpenCtpGateway(OpenCtpGateway&&) = delete;
  OpenCtpGateway& operator=(OpenCtpGateway&&) = delete;

  bool connect() override;
  void disconnect() override;
  bool connected() const override;
  bool send_new(const NewOrderIntent& intent) override;
  bool send_cancel(const CancelOrderIntent& intent) override;
  OpenOrderQueryResult query_open_orders() override;
  BrokerSnapshot query_snapshot();
  void set_report_handler(ReportHandler handler) override;

  std::size_t external_new_count() const;
  std::size_t external_cancel_count() const;
  TimeNs first_order_callback_ns(const std::string& order_id) const;
  std::optional<BrokerBinding> order_binding(const std::string& order_id) const;
  std::optional<OpenCtpOrderQuery> query_order_status(const std::string& order_id);
  std::string last_error() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

namespace openctp_detail {

bool price_to_ctp(Price price, Price tick, double& converted);
bool price_from_ctp(double price, Price tick, Price& converted);
bool integer_from_ctp(double value, std::int64_t& converted);
bool available_from_ctp(double value, Money& converted);
bool ratio_from_ctp(double ratio, std::int64_t scale, std::int64_t& converted);
char ctp_order_price_type(OpenCtpPriceType type, Side side);
char ctp_order_price_type(OrderPriceType type, Side side);
char ctp_offset(Offset offset);
char ctp_time_condition(TimeInForce time_in_force);
std::optional<Instrument> translate_instrument(const CThostFtdcInstrumentField& instrument);
bool apply_margin_rate(Instrument& instrument, const CThostFtdcInstrumentMarginRateField& margin);
bool apply_commission_rate(Instrument& instrument,
                           const CThostFtdcInstrumentCommissionRateField& commission);
bool apply_position(Account& account, const CThostFtdcInvestorPositionField& position);
std::optional<BrokerOrder> translate_broker_order(const CThostFtdcOrderField& order,
                                                  const std::string& order_id, Price tick);
std::optional<Trade> translate_broker_trade(const CThostFtdcTradeField& trade,
                                            const std::string& order_id, Price tick,
                                            TimeNs timestamp_ns);
std::optional<ExecutionReport> translate_order(const CThostFtdcOrderField& order,
                                               const std::string& order_id, TimeNs timestamp_ns);
std::optional<ExecutionReport> translate_trade(const CThostFtdcTradeField& trade,
                                               const std::string& order_id, Price tick,
                                               Quantity previous_cumulative,
                                               Quantity original_quantity, TimeNs timestamp_ns);

}  // namespace openctp_detail
}  // namespace oms
