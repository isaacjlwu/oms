#include "test_common.h"

#include <cstdlib>
#include <map>
#include <random>

namespace {

struct ReferenceOrder {
  oms::OrderStatus status{oms::OrderStatus::PendingNew};
  oms::Quantity cumulative{0};
  oms::Money reserved{0};
  oms::Quantity close_reserved{0};
  bool closing{false};
};

struct RunResult {
  std::uint64_t hash;
  std::size_t external_orders;
  std::size_t trades;
};

RunResult run_model(std::uint64_t seed, std::size_t commands) {
  constexpr std::size_t kOrders = 50000;
  oms::SimulatedGateway gateway(seed);
  gateway.set_auto_accept(false);
  gateway.set_auto_cancel(false);
  auto initial_account = test_account();
  initial_account.positions["IF.TEST"].long_yesterday.quantity = 1000000;
  oms::Oms oms(test_risk(), gateway, initial_account);
  gateway.connect();
  oms.drain_reports();

  std::mt19937_64 random(seed);
  std::map<std::string, ReferenceOrder> reference;
  std::vector<oms::NewOrderCommand> new_history;
  std::vector<oms::CancelOrderCommand> cancel_history;
  std::vector<std::string> order_ids;
  new_history.reserve(kOrders);
  oms::Money expected_cash = initial_account.cash;
  oms::Money expected_reserved = 0;
  std::size_t expected_trades = 0;
  std::size_t illegal_accepted = 0;

  const auto cancel_random_order = [&](std::size_t index) {
    const std::string order_id = order_ids[random() % order_ids.size()];
    ReferenceOrder& expected = reference.at(order_id);
    const oms::CancelOrderCommand cancel{"k-" + std::to_string(index), order_id,
                                        static_cast<oms::TimeNs>(index)};
    const auto result = oms.submit(cancel);
    cancel_history.push_back(cancel);
    if (oms::terminal(expected.status) || expected.status == oms::OrderStatus::PendingCancel) {
      if (result.code != oms::ErrorCode::InvalidState) {
        ++illegal_accepted;
      }
      return;
    }
    CHECK(result.ok());
    expected.status = oms::OrderStatus::PendingCancel;
    CHECK(oms.find_order(order_id)->status == expected.status);
    if ((random() & 1U) == 0) {
      const auto rejected = report("cr-" + std::to_string(index), order_id,
                                   oms::ReportType::CancelRejected);
      CHECK(oms.apply(rejected).ok());
      expected.status = expected.cumulative == 0 ? oms::OrderStatus::Accepted
                                                 : oms::OrderStatus::PartiallyFilled;
      if (index % 10 == 0) {
        CHECK(oms.apply(rejected).duplicate);
      }
    } else {
      const auto canceled = report("cx-" + std::to_string(index), order_id,
                                   oms::ReportType::Canceled);
      CHECK(oms.apply(canceled).ok());
      expected.status = oms::OrderStatus::Canceled;
      expected_cash += 0;  // Cash was already settled by trades; cancellation only releases reserve.
      expected_reserved -= expected.reserved;
      expected.reserved = 0;
      expected.close_reserved = 0;
    }
    CHECK(oms.find_order(order_id)->status == expected.status);
  };

  for (std::size_t index = 0; index < commands; ++index) {
    if (index < kOrders) {
      auto command = new_command("c-" + std::to_string(index), "o-" + std::to_string(index));
      command.account_id = "account-" + std::to_string(index % 4);
      command.strategy_id = "strategy-" + std::to_string(index % 3);
      const bool closing = index % 5 == 0;
      if (closing) {
        command.side = oms::Side::Sell;
        command.offset = oms::Offset::CloseYesterday;
        command.price = 101;
      }
      CHECK(oms.submit(command).ok());
      new_history.push_back(command);
      ReferenceOrder expected{oms::OrderStatus::PendingNew, 0, closing ? 0 : 1000,
                              closing ? 10 : 0, closing};
      expected_reserved += closing ? 0 : 1000;
      if (index % 13 == 0) {
        const auto rejected = report("r-" + std::to_string(index), command.order_id,
                                     oms::ReportType::Rejected);
        CHECK(oms.apply(rejected).ok());
        expected.status = oms::OrderStatus::Rejected;
        expected_reserved -= closing ? 0 : 1000;
        expected.reserved = 0;
        expected.close_reserved = 0;
      } else {
        const auto accepted = report("a-" + std::to_string(index), command.order_id,
                                     oms::ReportType::Accepted);
        CHECK(oms.apply(accepted).ok());
        expected.status = oms::OrderStatus::Accepted;
        if (index % 7 == 0) {
          auto execution = trade("t-" + std::to_string(index), command.order_id, 3, 3,
                                 closing ? 101 : 99);
          CHECK(oms.apply(execution).ok());
          expected.status = oms::OrderStatus::PartiallyFilled;
          expected.cumulative = 3;
          expected.reserved = closing ? 0 : 700;
          expected.close_reserved = closing ? 7 : 0;
          expected_reserved -= closing ? 0 : 300;
          expected_cash += closing ? 303 : -297;
          ++expected_trades;
          if (index % 70 == 0) {
            CHECK(oms.apply(execution).duplicate);
          }
        }
      }
      reference.emplace(command.order_id, expected);
      order_ids.push_back(command.order_id);
      CHECK(oms.find_order(command.order_id)->status == expected.status);
      continue;
    }

    if (random() % 5 != 0 && !new_history.empty()) {
      if ((random() & 1U) == 0 || cancel_history.empty()) {
        const auto& original = new_history[random() % new_history.size()];
        const auto result = oms.submit(original);
        CHECK(result.duplicate);
        CHECK(result.code == oms::ErrorCode::Ok);
      } else {
        const auto& original = cancel_history[random() % cancel_history.size()];
        CHECK(oms.submit(original).duplicate);
      }
    } else if (!reference.empty()) {
      cancel_random_order(index);
    }
  }

  CHECK(illegal_accepted == 0);
  CHECK(oms.state().account.cash == expected_cash);
  CHECK(oms.state().account.buy_reserved == expected_reserved);
  CHECK(oms.state().trades.size() == expected_trades);
  for (const auto& [order_id, expected] : reference) {
    const auto* actual = oms.find_order(order_id);
    CHECK(actual != nullptr);
    if (actual != nullptr) {
      CHECK(actual->status == expected.status);
      CHECK(actual->cumulative_quantity == expected.cumulative);
      CHECK(actual->buy_reserved == expected.reserved);
      CHECK(actual->close_reserved == expected.close_reserved);
    }
  }
  return RunResult{oms.hash(), gateway.external_new_count(), oms.state().trades.size()};
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t commands = argc > 1 ? std::stoull(argv[1]) : 1000000;
  const auto first = run_model(0x5eed1234, commands);
  const auto second = run_model(0x5eed1234, commands);
  CHECK(first.hash == second.hash);
  CHECK(first.external_orders == second.external_orders);
  CHECK(first.trades == second.trades);
  CHECK(first.external_orders == (commands < 50000 ? commands : 50000));
  std::cout << "deterministic commands=" << commands << " hash=" << first.hash
            << " external_orders=" << first.external_orders << " trades=" << first.trades << '\n';
  return finish("random_model_tests");
}
