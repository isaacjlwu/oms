#pragma once

#include <array>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace stats {

enum class Metric : std::size_t {
  T2O = 0,
  NetworkRxToMdCallback,
  MdCallbackToPublished,
  StrategyReadToPublished,
  RiskReadToPublished,
  SendEnterToReturn,
  MarketPublishedToStrategyRead,
  StrategyPublishedToRiskRead,
  RiskPublishedToSendEnter,
  SendEnterToNetworkTx,
  SendEnterToKernelSend,
  KernelSendToNetworkTx,
  Count,
};

enum class Diagnostic : std::size_t {
  SendReturnToNetworkTx = 0,
  SendReturnToKernelSend,
  Count,
};

std::string_view metric_name(Metric metric);
std::string_view diagnostic_name(Diagnostic diagnostic);

class Window {
 public:
  bool add(Metric metric, std::int64_t value_ns);
  void add_diagnostic(Diagnostic diagnostic, std::int64_t value_ns);
  void merge(const Window& other);
  void clear();
  std::uint64_t invalid_samples() const { return invalid_samples_; }
  void write_json(std::ostream& output, std::uint64_t window_end_mono_ns,
                  const std::map<std::string, std::uint64_t, std::less<>>& counters,
                  std::string_view sample_scope = "window") const;

 private:
  std::array<std::vector<std::int64_t>, static_cast<std::size_t>(Metric::Count)> samples_;
  std::array<std::vector<std::int64_t>, static_cast<std::size_t>(Diagnostic::Count)> diagnostics_;
  std::uint64_t invalid_samples_{0};
};

}  // namespace stats
