#include "test_common.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct TempDirectory {
  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("oms-recovery-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDirectory() { std::filesystem::remove_all(path); }
  std::filesystem::path path;
};

void snapshot_suffix_and_deduplication() {
  TempDirectory temp;
  const auto journal_path = temp.path / "orders.bin";
  const auto snapshot_path = temp.path / "orders.snapshot";
  std::uint64_t expected_hash = 0;
  oms::OmsState expected_state;
  {
    oms::SimulatedGateway gateway(11);
    auto journal = std::make_unique<oms::FileJournal>(journal_path, oms::JournalMode::Sync);
    oms::Oms oms(test_risk(), gateway, test_account(), std::move(journal));
    gateway.set_auto_accept(false);
    gateway.set_auto_cancel(false);
    gateway.connect();
    oms.drain_reports();
    CHECK(oms.submit(new_command()).ok());
    CHECK(oms.apply(report("a1", "o1", oms::ReportType::Accepted)).ok());
    CHECK(oms.apply(trade("t1", "o1", 4, 4, 99)).ok());
    write_snapshot(snapshot_path, oms.state());
    CHECK(oms.submit(oms::CancelOrderCommand{"k1", "o1", 1002}).ok());
    CHECK(oms.apply(report("cr1", "o1", oms::ReportType::CancelRejected)).ok());
    CHECK(oms.submit(new_command("c2", "o2", 5)).ok());
    auto accepted = report("a2", "o2", oms::ReportType::Accepted);
    accepted.leaves_quantity = 5;
    CHECK(oms.apply(accepted).ok());
    oms.flush();
    expected_hash = oms.hash();
    expected_state = oms.state();
  }

  oms::SimulatedGateway recovered_gateway(12);
  auto recovered = oms::recover_oms(test_risk(), recovered_gateway, journal_path, snapshot_path,
                                    std::make_unique<oms::MemoryJournal>(), test_account(), false);
  CHECK(recovered->hash() == expected_hash);
  CHECK(recovered->state() == expected_state);
  CHECK(recovered_gateway.external_new_count() == 0);
  CHECK(recovered->submit(new_command()).duplicate);
  CHECK(recovered->submit(new_command("c2", "o2", 5)).duplicate);
  CHECK(recovered->apply(trade("t1", "o1", 4, 4, 99)).duplicate);
  CHECK(recovered->state().trades.size() == 1);
  CHECK(recovered_gateway.external_new_count() == 0);

  const auto truncated_path = temp.path / "truncated.bin";
  std::filesystem::copy_file(journal_path, truncated_path);
  {
    std::ofstream output(truncated_path, std::ios::binary | std::ios::app);
    const char partial[] = {'O', 'M', 'S', 'J', '\x01'};
    output.write(partial, sizeof(partial));
  }
  const auto loaded = oms::load_journal(truncated_path);
  CHECK(loaded.truncated_tail);
  oms::SimulatedGateway truncated_gateway;
  auto truncated = oms::recover_oms(test_risk(), truncated_gateway, truncated_path, snapshot_path,
                                    std::make_unique<oms::MemoryJournal>(), test_account(), false);
  CHECK(truncated->hash() == expected_hash);
}

void inflight_reconcile_without_resend() {
  TempDirectory temp;
  const auto path = temp.path / "inflight.bin";
  oms::SimulatedGateway original_gateway;
  original_gateway.set_auto_accept(false);
  {
    oms::Oms oms(test_risk(), original_gateway, test_account(),
                 std::make_unique<oms::FileJournal>(path, oms::JournalMode::Sync));
    original_gateway.connect();
    oms.drain_reports();
    CHECK(oms.submit(new_command("pending-c", "pending-o")).ok());
    oms.flush();
  }

  auto reconciled = oms::recover_oms(test_risk(), original_gateway, path, {},
                                     std::make_unique<oms::MemoryJournal>(), test_account(), true);
  const auto* original_pending = reconciled->find_order("pending-o");
  CHECK(original_pending != nullptr);
  if (original_pending != nullptr) {
    CHECK(original_pending->status == oms::OrderStatus::PendingNew);
  }
  CHECK(reconciled->state().reconcile_required.empty());
  CHECK(original_gateway.external_new_count() == 1);

  oms::SimulatedGateway missing_gateway;
  auto missing = oms::recover_oms(test_risk(), missing_gateway, path, {},
                                  std::make_unique<oms::MemoryJournal>(), test_account());
  CHECK(missing->state().reconcile_required.contains("pending-o"));
  CHECK(missing_gateway.external_new_count() == 0);
  CHECK(missing->state().orders.size() == 1);
  const auto reconcile_result = missing->apply(
      report("need-human", "pending-o", oms::ReportType::ReconcileRequired));
  CHECK(reconcile_result.ok());
  CHECK(!reconcile_result.duplicate);
  const auto* pending_order = missing->find_order("pending-o");
  CHECK(pending_order != nullptr);
  if (pending_order != nullptr) {
    CHECK(pending_order->status == oms::OrderStatus::PendingNew);
  }
}

void rate_window_survives_snapshot() {
  TempDirectory temp;
  const auto journal_path = temp.path / "rate.bin";
  const auto snapshot_path = temp.path / "rate.snapshot";
  oms::RiskConfig config = test_risk_config();
  config.max_orders_per_window = 1;
  config.rate_window_ns = 1000;
  std::uint64_t expected_hash = 0;
  oms::SimulatedGateway gateway;
  gateway.set_auto_accept(false);
  {
    oms::Oms oms(test_risk(config), gateway, test_account(),
                 std::make_unique<oms::FileJournal>(journal_path, oms::JournalMode::Sync));
    gateway.connect();
    oms.drain_reports();
    auto first = new_command("rate-c1", "rate-o1");
    first.timestamp_ns = 10000;
    CHECK(oms.submit(first).ok());
    write_snapshot(snapshot_path, oms.state());
    auto second = new_command("rate-c2", "rate-o2");
    second.timestamp_ns = 10001;
    const auto rejected = oms.submit(second);
    CHECK(rejected.code == oms::ErrorCode::RiskRejected);
    CHECK(rejected.risk == oms::RiskReason::OrderRate);
    expected_hash = oms.hash();
  }
  auto recovered = oms::recover_oms(test_risk(config), gateway, journal_path, snapshot_path,
                                    std::make_unique<oms::MemoryJournal>(), test_account(), false);
  CHECK(recovered->hash() == expected_hash);
  CHECK(recovered->state().orders.size() == 1);
  CHECK(recovered->find_order("rate-o2") == nullptr);
  CHECK(recovered->state().commands.at("rate-c2").result.risk == oms::RiskReason::OrderRate);
}

void buffered_restart_preserves_business_state() {
  TempDirectory temp;
  const auto path = temp.path / "buffered.bin";
  std::uint64_t hash = 0;
  {
    oms::SimulatedGateway gateway;
    oms::Oms oms(test_risk(), gateway, test_account(),
                 std::make_unique<oms::FileJournal>(path, oms::JournalMode::Buffered, 2));
    gateway.connect();
    oms.drain_reports();
    CHECK(oms.submit(new_command()).ok());
    oms.drain_reports();
    CHECK(oms.apply(trade("buffered-t", "o1", 1, 1)).ok());
    oms.flush();
    hash = oms.hash();
  }
  oms::SimulatedGateway gateway;
  auto recovered = oms::recover_oms(test_risk(), gateway, path, {},
                                    std::make_unique<oms::MemoryJournal>(), test_account(), false);
  CHECK(recovered->hash() == hash);
  CHECK(recovered->state().account.cash == 99999900);
}

void crash_boundary_between_sync_and_buffered() {
  TempDirectory temp;
  const auto run_child = [](const std::filesystem::path& path, oms::JournalMode mode) {
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
      oms::SimulatedGateway gateway;
      gateway.set_auto_accept(false);
      oms::Oms oms(test_risk(), gateway, test_account(),
                   std::make_unique<oms::FileJournal>(path, mode, 1024));
      gateway.connect();
      oms.drain_reports();
      const auto result = oms.submit(new_command("crash-c", "crash-o"));
      _exit(result.ok() ? 0 : 2);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  };

  const auto sync_path = temp.path / "crash-sync.bin";
  run_child(sync_path, oms::JournalMode::Sync);
  oms::SimulatedGateway sync_gateway;
  auto sync = oms::recover_oms(test_risk(), sync_gateway, sync_path, {},
                               std::make_unique<oms::MemoryJournal>(), test_account());
  CHECK(sync->find_order("crash-o") != nullptr);
  CHECK(sync->state().commands.contains("crash-c"));

  const auto buffered_path = temp.path / "crash-buffered.bin";
  run_child(buffered_path, oms::JournalMode::Buffered);
  oms::SimulatedGateway buffered_gateway;
  auto buffered = oms::recover_oms(test_risk(), buffered_gateway, buffered_path, {},
                                   std::make_unique<oms::MemoryJournal>(), test_account());
  CHECK(buffered->find_order("crash-o") == nullptr);
  CHECK(buffered->state().commands.empty());
}

void restart_adopts_and_cancels_unique_external_order() {
  TempDirectory temp;
  const auto path = temp.path / "adopt.bin";
  oms::SimulatedGateway gateway;
  gateway.set_auto_accept(false);
  gateway.connect();
  oms::BrokerOrder external;
  external.intent = oms::NewOrderIntent{"old-c", "old-o", "IF.TEST", oms::Side::Buy, 100, 1,
                                        "owner", "account", "old-strategy", oms::Offset::Open,
                                        oms::TimeInForce::GFD, oms::OrderPriceType::Limit,
                                        "IF.TEST", {}};
  external.intent.binding.order_ref = "77";
  external.intent.binding.order_sys_id = "88";
  external.status = oms::OrderStatus::PendingNew;
  external.leaves_quantity = 1;
  CHECK(gateway.send_new(external.intent));
  {
    auto oms = oms::recover_oms(test_risk(), gateway, path, {},
                                std::make_unique<oms::FileJournal>(path, oms::JournalMode::Sync),
                                test_account(), true);
    CHECK(oms->state().reconcile_required.contains("old-o"));
    CHECK(oms->adopt_order(external).ok());
    CHECK(oms->submit(oms::CancelOrderCommand{"old-cancel", "old-o", 1000}).ok());
    oms->drain_reports();
    CHECK(oms->find_order("old-o")->status == oms::OrderStatus::Canceled);
    CHECK(oms->set_kill_switch("global", "", false, "resolved", 1001).ok());
    oms->flush();
  }
  const auto external_orders = gateway.external_new_count();
  const auto external_cancels = gateway.external_cancel_count();
  auto recovered = oms::recover_oms(test_risk(), gateway, path, {},
                                    std::make_unique<oms::MemoryJournal>(), test_account(), true);
  CHECK(recovered->find_order("old-o")->status == oms::OrderStatus::Canceled);
  CHECK(!recovered->state().kill_switch.global);
  CHECK(gateway.external_new_count() == external_orders);
  CHECK(gateway.external_cancel_count() == external_cancels);
}

void unsupported_query_locks_without_resend() {
  TempDirectory temp;
  const auto path = temp.path / "unsupported.bin";
  {
    oms::SimulatedGateway gateway;
    gateway.set_auto_accept(false);
    oms::Oms oms(test_risk(), gateway, test_account(),
                 std::make_unique<oms::FileJournal>(path, oms::JournalMode::Sync));
    gateway.connect();
    oms.drain_reports();
    CHECK(oms.submit(new_command()).ok());
  }
  oms::SimulatedGateway gateway;
  gateway.set_query_status(oms::QueryStatus::Unsupported);
  auto recovered = oms::recover_oms(test_risk(), gateway, path, {},
                                    std::make_unique<oms::MemoryJournal>(), test_account(), true);
  CHECK(recovered->state().reconcile_required.contains("o1"));
  CHECK(recovered->state().kill_switch.global);
  CHECK(recovered->state().snapshot_health.at("orders") == oms::QueryStatus::Unsupported);
  CHECK(gateway.external_new_count() == 0);
}

}  // namespace

int main() {
  snapshot_suffix_and_deduplication();
  inflight_reconcile_without_resend();
  rate_window_survives_snapshot();
  buffered_restart_preserves_business_state();
  crash_boundary_between_sync_and_buffered();
  restart_adopts_and_cancels_unique_external_order();
  unsupported_query_locks_without_resend();
  return finish("recovery_tests");
}
