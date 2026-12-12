#include "latency_stats.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <ostream>
#include <sstream>

namespace stats {
namespace {

std::int64_t percentile(const std::vector<std::int64_t>& sorted, double quantile) {
  if (sorted.empty()) return 0;
  const double rank = std::ceil(quantile * static_cast<double>(sorted.size()));
  const std::size_t index = rank <= 1 ? 0 : static_cast<std::size_t>(rank) - 1;
  return sorted[std::min(index, sorted.size() - 1)];
}

std::string summary_json(std::vector<std::int64_t> values) {
  if (values.empty()) {
    return "{\"count\":0,\"p50\":null,\"p90\":null,\"p99\":null,\"p999\":null,"
           "\"max\":null,\"mean\":null}";
  }
  std::sort(values.begin(), values.end());
  long double sum = 0;
  for (const std::int64_t value : values) sum += value;
  const long double mean = sum / static_cast<long double>(values.size());
  std::ostringstream output;
  output << "{\"count\":" << values.size() << ",\"p50\":" << percentile(values, 0.50)
         << ",\"p90\":" << percentile(values, 0.90) << ",\"p99\":"
         << percentile(values, 0.99) << ",\"p999\":" << percentile(values, 0.999)
         << ",\"max\":" << values.back() << ",\"mean\":" << std::fixed
         << std::setprecision(3) << static_cast<double>(mean) << '}';
  return output.str();
}

}  // namespace

std::string_view metric_name(Metric metric) {
  constexpr std::array<std::string_view, static_cast<std::size_t>(Metric::Count)> names = {
      "t2o",
      "network_rx_to_md_callback",
      "md_callback_to_published",
      "strategy_read_to_published",
      "risk_read_to_published",
      "send_enter_to_return",
      "market_published_to_strategy_read",
      "strategy_published_to_risk_read",
      "risk_published_to_send_enter",
      "send_enter_to_network_tx",
      "send_enter_to_kernel_send",
      "kernel_send_to_network_tx",
  };
  return names[static_cast<std::size_t>(metric)];
}

std::string_view diagnostic_name(Diagnostic diagnostic) {
  constexpr std::array<std::string_view, static_cast<std::size_t>(Diagnostic::Count)> names = {
      "send_return_to_network_tx",
      "send_return_to_kernel_send",
  };
  return names[static_cast<std::size_t>(diagnostic)];
}

bool Window::add(Metric metric, std::int64_t value_ns) {
  if (value_ns < 0) {
    ++invalid_samples_;
    return false;
  }
  samples_[static_cast<std::size_t>(metric)].push_back(value_ns);
  return true;
}

void Window::add_diagnostic(Diagnostic diagnostic, std::int64_t value_ns) {
  diagnostics_[static_cast<std::size_t>(diagnostic)].push_back(value_ns);
}

void Window::merge(const Window& other) {
  for (std::size_t i = 0; i < samples_.size(); ++i) {
    samples_[i].insert(samples_[i].end(), other.samples_[i].begin(), other.samples_[i].end());
  }
  for (std::size_t i = 0; i < diagnostics_.size(); ++i) {
    diagnostics_[i].insert(diagnostics_[i].end(), other.diagnostics_[i].begin(),
                           other.diagnostics_[i].end());
  }
  invalid_samples_ += other.invalid_samples_;
}

void Window::clear() {
  for (auto& values : samples_) values.clear();
  for (auto& values : diagnostics_) values.clear();
  invalid_samples_ = 0;
}

void Window::write_json(
    std::ostream& output, std::uint64_t window_end_mono_ns,
    const std::map<std::string, std::uint64_t, std::less<>>& counters,
    std::string_view sample_scope) const {
  output << "{\"sample_scope\":\"" << sample_scope
         << "\",\"clock\":\"CLOCK_MONOTONIC\",\"unit\":\"ns\",\"window_end_mono_ns\":"
         << window_end_mono_ns << ",\"metrics\":{";
  for (std::size_t i = 0; i < samples_.size(); ++i) {
    if (i != 0) output << ',';
    output << '"' << metric_name(static_cast<Metric>(i)) << "\":"
           << summary_json(samples_[i]);
  }
  output << "},\"diagnostics\":{";
  for (std::size_t i = 0; i < diagnostics_.size(); ++i) {
    if (i != 0) output << ',';
    output << '"' << diagnostic_name(static_cast<Diagnostic>(i)) << "\":"
           << summary_json(diagnostics_[i]);
  }
  output << "},\"counters\":{";
  bool first = true;
  for (const auto& [name, value] : counters) {
    if (!first) output << ',';
    first = false;
    output << '"' << name << "\":" << value;
  }
  if (!first) output << ',';
  output << "\"invalid_latency\":" << invalid_samples_ << "}}\n";
}

}  // namespace stats
