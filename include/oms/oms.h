#pragma once

#include "oms/domain.h"
#include "oms/gateway.h"
#include "oms/journal.h"
#include "oms/risk.h"

#include <atomic>
#include <memory>
#include <unordered_set>

namespace oms {

class Oms {
 public:
  Oms(RiskEngine risk, TradeGateway& gateway, Account initial_account = {},
      std::unique_ptr<Journal> journal = {});

  Result submit(const NewOrderCommand& command);
  Result submit(const CancelOrderCommand& command);
  Result apply(const ExecutionReport& report);
  Result apply(const MarketSnapshot& market);
  Result apply_snapshot(const BrokerSnapshot& snapshot);
  Result adopt_order(const BrokerOrder& order);
  Result set_kill_switch(std::string scope, std::string key, bool enabled, std::string reason,
                         TimeNs timestamp_ns);
  // Must be called on the OMS writer thread between commands; the new rules
  // apply to every following command without changing order or position state.
  Result set_risk_config(RiskConfig config);
  bool enqueue_report(const ExecutionReport& report);
  bool enqueue_market(const MarketSnapshot& market);
  std::size_t drain_reports(std::size_t maximum = 0);
  std::size_t drain_markets(std::size_t maximum = 0);
  Result take_deferred_error();

  void restore(const OmsState* snapshot, const std::vector<JournalRecord>& records,
               bool reconcile = true);
  void reconcile_with_gateway();
  void flush();

  const OmsState& state() const { return state_; }
  const Order* find_order(std::string_view order_id) const;
  std::uint64_t hash() const { return state_hash(state_); }
  void reserve_state(std::size_t orders, std::size_t trades);
  void set_retain_reports(bool enabled);

 private:
  Result submit_command(const Command& command);
  Result submit_new(const NewOrderCommand& command);
  Result submit_cancel(const CancelOrderCommand& command);
  Result apply_report(const ExecutionReport& report);
  Result duplicate_command(const CommandRecord& record) const;
  Result replay(const JournalRecord& record);
  void append_journal(const JournalPayload& payload);
  void apply_risk_plan(const RiskPlan& plan);
  void release_reservation(Order& order);
  void add_active(Order& order);
  void remove_active(Order& order);
  void change_exposure(const Order& order, int direction);
  void change_turnover(const NewOrderCommand& command, Money actual_delta, Money reserved_delta);
  void record_outcome(const Order& order, TimeNs timestamp_ns, bool new_order, bool cancel,
                      bool rejected);
  void lock(std::string scope, std::string key, std::string reason, TimeNs timestamp_ns);
  NewOrderIntent intent_for(const Order& order) const;
  std::vector<NewOrderIntent> open_intents() const;
  void rebuild_derived();

  RiskEngine risk_;
  TradeGateway& gateway_;
  std::unique_ptr<Journal> journal_;
  OmsState state_;
  std::map<std::string, std::size_t, std::less<>> trade_index_;
  bool retain_reports_{true};
  std::unordered_set<std::uint64_t> report_id_hashes_;
  BoundedReportQueue report_queue_;
  BoundedMarketQueue market_queue_;
  std::atomic<bool> report_overflow_{false};
  std::atomic<bool> market_overflow_{false};
  Result deferred_error_{};
  bool recovering_{false};
};

std::unique_ptr<Oms> recover_oms(RiskEngine risk, TradeGateway& gateway,
                                 const std::filesystem::path& journal_path,
                                 const std::filesystem::path& snapshot_path,
                                 std::unique_ptr<Journal> new_journal,
                                 Account initial_account, bool reconcile = true);

}  // namespace oms
