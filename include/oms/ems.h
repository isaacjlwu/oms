#pragma once

#include "oms/domain.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oms {

class Oms;
class EmsStore;

enum class AlgoType : std::uint8_t { Twap = 1, Vwap = 2, Pov = 3, Iceberg = 4 };
const char* to_string(AlgoType algo);

enum class ParentStatus : std::uint8_t {
  Pending = 1,
  Running = 2,
  Completed = 3,
  Canceled = 4,
  Expired = 5,
  Failed = 6,
};
const char* to_string(ParentStatus status);

// A parent order is sliced by EMS and each child is submitted to OMS as an
// ordinary NewOrderCommand. EMS never talks to a gateway directly.
struct ParentOrderRequest {
  std::string parent_id;
  std::string instrument_id;
  Side side{Side::Buy};
  Offset offset{Offset::Open};
  Quantity quantity{0};
  // Iceberg display size / POV maximum child size. TWAP and VWAP use it only
  // to derive a slice count when slice_count is zero.
  Quantity child_quantity{0};
  Price limit_price{0};
  // Added to best bid for buys and best ask for sells. Pass a negative value
  // to quote more passively when the venue allows it.
  Price price_offset{0};
  AlgoType algo{AlgoType::Twap};
  TimeNs start_ns{0};
  TimeNs end_ns{0};
  std::size_t slice_count{0};
  TimeNs slice_interval_ns{0};
  std::vector<std::uint32_t> volume_profile;
  std::uint32_t participation_ppm{0};
  TimeInForce time_in_force{TimeInForce::GFD};
  std::string owner_id;
  std::string account_id;
  std::string strategy_id;
  std::string market_instrument_id;
};

struct EmsResult {
  Result result;
  std::string parent_id;
  std::string child_order_id;
  bool ok() const { return result.ok(); }
  bool operator==(const EmsResult&) const = default;
};

struct ParentOrderState {
  ParentOrderRequest request;
  ParentStatus status{ParentStatus::Pending};
  Quantity filled_quantity{0};
  Quantity sent_quantity{0};
  std::uint64_t child_sequence{0};
  std::uint64_t cancel_sequence{0};
  TimeNs next_due_ns{0};
  std::string active_child_id;
  Quantity active_child_reported{0};
  std::size_t next_slice{0};
  std::vector<TimeNs> slice_times;
  std::vector<Quantity> slice_quantities;
  std::uint64_t pov_volume{0};
  std::string stop_reason;
};

class Ems {
 public:
  explicit Ems(Oms& oms);
  Ems(Oms& oms, EmsStore& store);

  EmsResult submit(const ParentOrderRequest& request, TimeNs now_ns);
  Result cancel(std::string_view parent_id, TimeNs now_ns);

  // Restores parent orders from the attached shared-memory table. Call after
  // the OMS has completed its own recovery and before accepting new parents.
  bool recover_from_store(std::string& error);
  bool persist_all(std::string& error);
  const std::string& last_store_error() const { return store_error_; }

  // Advances every parent. market_volume_delta is the traded volume observed
  // since the previous call and is used by POV parents only.
  std::vector<EmsResult> on_timer(TimeNs now_ns, Quantity market_volume_delta = 0);
  void update_market(const MarketSnapshot& market);

  const ParentOrderState* find_parent(std::string_view parent_id) const;
  std::size_t active_parent_count() const;

 private:
  bool build_schedule(ParentOrderState& parent);
  std::optional<Price> passive_price(const ParentOrderRequest& request) const;
  void reconcile_child(ParentOrderState& parent);
  Result send_child(ParentOrderState& parent, Quantity quantity, TimeNs now_ns);
  void finalize(ParentOrderState& parent, TimeNs now_ns);
  bool persist(const ParentOrderState& parent);

  Oms& oms_;
  EmsStore* store_{nullptr};
  std::string store_error_;
  std::map<std::string, ParentOrderState, std::less<>> parents_;
  std::map<std::string, MarketSnapshot, std::less<>> markets_;
};

}  // namespace oms
