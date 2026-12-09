#pragma once

#include "oms/domain.h"

#include <map>
#include <vector>

namespace oms {

struct InstrumentPnl {
  Quantity net{0};
  Money average_price{0};
  Money realized{0};
  bool operator==(const InstrumentPnl&) const = default;
};

struct PnlSnapshot {
  Money realized{0};
  Money unrealized{0};
  std::map<std::string, InstrumentPnl, std::less<>> instruments;
  Money total() const;
  bool operator==(const PnlSnapshot&) const = default;
};

// Trades are replayed into signed positions with an average cost. Fees are not
// included; callers keep fee accounting separate.
PnlSnapshot compute_pnl(const std::vector<Trade>& trades,
                        const std::map<std::string, MarketSnapshot, std::less<>>& markets,
                        const std::map<std::string, Instrument, std::less<>>& instruments);

}  // namespace oms
