#pragma once

#include "oms/domain.h"

namespace oms {

class RiskEngine {
 public:
  RiskEngine(std::map<std::string, Instrument, std::less<>> instruments, RiskConfig config);

  RiskPlan check_new(const NewOrderCommand& command, const OmsState& state) const;

  const RiskConfig& config() const { return config_; }
  RiskEngine with_config(RiskConfig config) const;
  const Instrument* find_instrument(std::string_view instrument_id) const;
  const std::map<std::string, Instrument, std::less<>>& instruments() const { return instruments_; }

 private:
  std::map<std::string, Instrument, std::less<>> instruments_;
  RiskConfig config_;
};

}  // namespace oms
