#include "oms/pnl.h"

#include <algorithm>
#include <limits>

namespace oms {
namespace {

__extension__ using WideInteger = __int128;

Money clamp_money(WideInteger value) {
  if (value > std::numeric_limits<Money>::max()) {
    return std::numeric_limits<Money>::max();
  }
  if (value < std::numeric_limits<Money>::min()) {
    return std::numeric_limits<Money>::min();
  }
  return static_cast<Money>(value);
}

Quantity magnitude(Quantity value) { return value >= 0 ? value : -value; }

void apply_trade(InstrumentPnl& pnl, Price price, Quantity signed_quantity) {
  if (signed_quantity == 0 || price <= 0) {
    return;
  }
  const Quantity quantity = magnitude(signed_quantity);
  if (pnl.net == 0 || (pnl.net > 0) == (signed_quantity > 0)) {
    const Quantity before = magnitude(pnl.net);
    const WideInteger cost = static_cast<WideInteger>(pnl.average_price) * before +
                             static_cast<WideInteger>(price) * quantity;
    pnl.net += signed_quantity;
    const Quantity after = magnitude(pnl.net);
    pnl.average_price = after == 0 ? 0 : clamp_money(cost / after);
    return;
  }
  const Quantity before = magnitude(pnl.net);
  const Quantity closed = std::min(before, quantity);
  const WideInteger realized = pnl.net > 0
                                   ? static_cast<WideInteger>(price - pnl.average_price) * closed
                                   : static_cast<WideInteger>(pnl.average_price - price) * closed;
  pnl.realized = clamp_money(static_cast<WideInteger>(pnl.realized) + realized);
  const bool was_long = pnl.net > 0;
  pnl.net += signed_quantity;
  if (pnl.net == 0) {
    pnl.average_price = 0;
  } else if ((pnl.net > 0) != was_long) {
    pnl.average_price = price;
  }
}

}  // namespace

Money PnlSnapshot::total() const {
  return clamp_money(static_cast<WideInteger>(realized) + unrealized);
}

PnlSnapshot compute_pnl(const std::vector<Trade>& trades,
                        const std::map<std::string, MarketSnapshot, std::less<>>& markets,
                        const std::map<std::string, Instrument, std::less<>>& instruments) {
  PnlSnapshot result;
  for (const Trade& trade : trades) {
    InstrumentPnl& pnl = result.instruments[trade.instrument_id];
    const Quantity signed_quantity = trade.side == Side::Buy ? trade.quantity : -trade.quantity;
    apply_trade(pnl, trade.price, signed_quantity);
  }
  for (auto& [instrument_id, pnl] : result.instruments) {
    result.realized = clamp_money(static_cast<WideInteger>(result.realized) + pnl.realized);
    if (pnl.net == 0) {
      continue;
    }
    Price mark = pnl.average_price;
    const auto market = markets.find(instrument_id);
    if (market != markets.end() && market->second.last_price > 0) {
      mark = market->second.last_price;
    }
    Quantity multiple = 1;
    const auto instrument = instruments.find(instrument_id);
    if (instrument != instruments.end() && instrument->second.volume_multiple > 0) {
      multiple = instrument->second.volume_multiple;
    }
    const WideInteger unrealized =
        pnl.net > 0
            ? static_cast<WideInteger>(mark - pnl.average_price) * pnl.net * multiple
            : static_cast<WideInteger>(pnl.average_price - mark) * (-pnl.net) * multiple;
    result.unrealized = clamp_money(static_cast<WideInteger>(result.unrealized) + unrealized);
  }
  return result;
}

}  // namespace oms
