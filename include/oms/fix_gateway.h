#pragma once

#include "oms/gateway.h"

#include <cstdint>
#include <memory>
#include <string>

namespace oms {

struct QuickFixConfig {
  std::string host{"127.0.0.1"};
  std::uint16_t port{0};
  std::string sender_comp_id;
  std::string target_comp_id;
  std::string fix44_xml_path;
  std::string file_store_directory;
};

class QuickFixGateway final : public TradeGateway {
 public:
  explicit QuickFixGateway(QuickFixConfig config);
  ~QuickFixGateway() override;

  QuickFixGateway(const QuickFixGateway&) = delete;
  QuickFixGateway& operator=(const QuickFixGateway&) = delete;
  QuickFixGateway(QuickFixGateway&&) = delete;
  QuickFixGateway& operator=(QuickFixGateway&&) = delete;

  bool connect() override;
  void disconnect() override;
  bool connected() const override;
  bool send_new(const NewOrderIntent& intent) override;
  bool send_cancel(const CancelOrderIntent& intent) override;
  OpenOrderQueryResult query_open_orders() override;
  void set_report_handler(ReportHandler handler) override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace oms
