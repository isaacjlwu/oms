#include "correlation.h"
#include "flow_parser.h"
#include "packet_abi.h"
#include "shm_observer.h"

#include "market/live/config.h"
#include "market/live/protocol.h"

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <signal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#ifndef BPF_OBJECT_PATH
#define BPF_OBJECT_PATH "packet_capture.bpf.o"
#endif

namespace {

std::atomic<bool> stopping{false};

std::optional<std::string> exact_leaf_text(ctpwire::View payload) {
  if (payload.empty() || payload.size() > 128) return std::nullopt;
  std::size_t used = 0;
  while (used < payload.size() && payload[used] != 0) ++used;
  if (used == 0) return std::nullopt;
  for (std::size_t i = 0; i < used; ++i) {
    if (payload[i] < 0x20 || payload[i] > 0x7e) return std::nullopt;
  }
  for (std::size_t i = used; i < payload.size(); ++i) {
    if (payload[i] != 0 && payload[i] != ' ') return std::nullopt;
  }
  std::string text(reinterpret_cast<const char*>(payload.data()), used);
  while (!text.empty() && text.back() == ' ') text.pop_back();
  return text;
}

void on_signal(int) { stopping.store(true, std::memory_order_relaxed); }

std::int64_t now_ns() { return live::monotonic_now_ns(); }

template <typename T>
T parse_number(std::string_view text, const char* name) {
  T value{};
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || result.ec != std::errc{} || result.ptr != text.data() + text.size())
    throw std::runtime_error(std::string("invalid numeric option: ") + name);
  return value;
}

struct Endpoint {
  std::array<std::uint8_t, 16> address{};
  std::uint16_t port{0};
  std::uint8_t family{0};
};

Endpoint parse_endpoint(std::string value, const char* name, bool require_port) {
  constexpr std::string_view prefix = "tcp://";
  if (value.starts_with(prefix)) value = value.substr(prefix.size());
  std::string address;
  std::string port;
  if (!value.empty() && value.front() == '[') {
    const std::size_t close = value.find(']');
    if (close == std::string::npos) throw std::runtime_error(std::string("invalid IPv6 endpoint: ") + name);
    address = value.substr(1, close - 1);
    if (close + 1 < value.size()) {
      if (value[close + 1] != ':') throw std::runtime_error(std::string("invalid endpoint: ") + name);
      port = value.substr(close + 2);
    }
  } else {
    const std::size_t separator = value.rfind(':');
    if (separator == std::string::npos) {
      address = value;
    } else {
      address = value.substr(0, separator);
      port = value.substr(separator + 1);
      if (address.find(':') != std::string::npos)
        throw std::runtime_error("IPv6 endpoints must use [address]:port");
    }
  }
  if (address.empty() || (require_port && port.empty()))
    throw std::runtime_error(std::string("endpoint requires address and port: ") + name);
  Endpoint result;
  if (::inet_pton(AF_INET, address.c_str(), result.address.data()) == 1) {
    result.family = 4;
  } else if (::inet_pton(AF_INET6, address.c_str(), result.address.data()) == 1) {
    result.family = 6;
  } else {
    throw std::runtime_error(std::string("endpoint address must be numeric IPv4/IPv6: ") + name);
  }
  if (!port.empty()) {
    const std::uint32_t parsed = parse_number<std::uint32_t>(port, name);
    if (parsed == 0 || parsed > 65535) throw std::runtime_error(std::string("invalid port: ") + name);
    result.port = static_cast<std::uint16_t>(parsed);
  }
  return result;
}

capture_filter make_filter(const Endpoint& remote, const std::optional<Endpoint>& local) {
  if (local && local->family != remote.family)
    throw std::runtime_error("local and remote endpoint families must match");
  capture_filter result{};
  result.enabled = 1;
  result.family = remote.family;
  result.protocol = IPPROTO_TCP;
  result.remote_port = remote.port;
  std::copy(remote.address.begin(), remote.address.end(), result.remote_addr);
  if (local) {
    result.local_port = local->port;
    std::copy(local->address.begin(), local->address.end(), result.local_addr);
  }
  return result;
}

struct Options {
  Endpoint md;
  Endpoint td;
  std::optional<Endpoint> md_local;
  std::optional<Endpoint> td_local;
  std::string object_path{BPF_OBJECT_PATH};
  std::string ifname;
  std::uint32_t interval_ms{1000};
  std::uint32_t gap_timeout_ms{200};
  bool observe_shm{true};
};

void usage(std::ostream& output) {
  output << "usage: latency_collector --md-front IP:PORT --td-front IP:PORT [options]\n"
            "  --md-local IP:PORT       optional local MD five-tuple endpoint\n"
            "  --td-local IP:PORT       optional local TD five-tuple endpoint\n"
            "  --object PATH            packet_capture.bpf.o path\n"
            "  --ifname NAME            clsact TC ingress/egress interface\n"
            "  --interval-ms N          JSON reporting period (default 1000)\n"
            "  --gap-timeout-ms N       TCP gap reset timeout (default 200)\n"
            "  --no-shm                 capture/parse only; disables business correlation\n"
            "IPv6 endpoints use [address]:port. All timestamps are CLOCK_MONOTONIC ns.\n";
}

Options parse_options(int argc, char** argv) {
  Options options;
  bool have_md = false;
  bool have_td = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument(argv[i]);
    const auto next = [&]() -> std::string {
      if (i + 1 >= argc) throw std::runtime_error("missing value for " + std::string(argument));
      return argv[++i];
    };
    if (argument == "--help") {
      usage(std::cout);
      std::exit(0);
    } else if (argument == "--md-front") {
      options.md = parse_endpoint(next(), "md-front", true);
      have_md = true;
    } else if (argument == "--td-front") {
      options.td = parse_endpoint(next(), "td-front", true);
      have_td = true;
    } else if (argument == "--md-local") {
      options.md_local = parse_endpoint(next(), "md-local", true);
    } else if (argument == "--td-local") {
      options.td_local = parse_endpoint(next(), "td-local", true);
    } else if (argument == "--object") {
      options.object_path = next();
    } else if (argument == "--ifname") {
      options.ifname = next();
    } else if (argument == "--interval-ms") {
      options.interval_ms = parse_number<std::uint32_t>(next(), "interval-ms");
    } else if (argument == "--gap-timeout-ms") {
      options.gap_timeout_ms = parse_number<std::uint32_t>(next(), "gap-timeout-ms");
    } else if (argument == "--no-shm") {
      options.observe_shm = false;
    } else {
      throw std::runtime_error("unknown option: " + std::string(argument));
    }
  }
  if (!have_md || !have_td || options.ifname.empty() || options.interval_ms == 0 ||
      options.gap_timeout_ms == 0) {
    usage(std::cerr);
    throw std::runtime_error("both fronts, an interface and positive timeouts are required");
  }
  return options;
}

struct FlowKey {
  std::array<std::uint8_t, 16> source{};
  std::array<std::uint8_t, 16> destination{};
  std::uint16_t source_port{0};
  std::uint16_t destination_port{0};
  std::uint8_t direction{0};
  std::uint8_t family{0};

  bool operator<(const FlowKey& other) const {
    return std::tie(direction, family, source, destination, source_port, destination_port) <
           std::tie(other.direction, other.family, other.source, other.destination,
                    other.source_port, other.destination_port);
  }
};

class ObserverSet {
 public:
  explicit ObserverSet(correlate::Correlator& correlator) : correlator_(correlator) {}

  void poll(std::int64_t now) {
    if (now >= next_retry_ns_) {
      open_missing();
      next_retry_ns_ = now + 1'000'000'000LL;
    }
    observe_ticks();
    observe_intents();
    observe_risk();
    observe_events();
  }

  std::uint64_t overrun() const {
    return (ticks ? ticks->overrun() : 0) + (intents ? intents->overrun() : 0) +
           (risk ? risk->overrun() : 0) + (events ? events->overrun() : 0);
  }
  std::uint64_t open_failures() const { return open_failures_; }

  // #region debug-point A/B/E:observer-state
  void debug_counters(std::map<std::string, std::uint64_t, std::less<>>& counters) const {
    auto add = [&counters](const char* name, const auto& value) {
      counters[std::string("debug_") + name + "_attached"] = value ? 1 : 0;
      counters[std::string("debug_") + name + "_observed"] = value ? value->observed() : 0;
      counters[std::string("debug_") + name + "_overrun"] = value ? value->overrun() : 0;
    };
    add("ticks", ticks);
    add("intents", intents);
    add("risk", risk);
    add("events", events);
  }
  // #endregion

 private:
  template <typename T, typename Observer>
  void open_one(std::unique_ptr<Observer>& target, const char* name, std::size_t capacity) {
    if (target) return;
    try {
      target = std::make_unique<Observer>(name, capacity);
      std::cerr << "observing read-only SHM " << name << " from cursor 0\n";
    } catch (const std::exception& error) {
      ++open_failures_;
      if (open_failures_ == 1 || open_failures_ % 10 == 0)
        std::cerr << "SHM observer: " << error.what() << '\n';
    }
  }

  void open_missing() {
    open_one<live::NormalizedTick>(ticks, live::kTickQueue, 0);
    open_one<live::OrderIntent>(intents, live::kIntentQueue, live::kOrderCapacity);
    open_one<live::RiskDecision>(risk, live::kRiskQueue, live::kOrderCapacity);
    open_one<live::OrderEvent>(events, live::kOrderEventQueue, live::kOrderCapacity);
  }

  void observe_ticks() {
    if (!ticks) return;
    live::NormalizedTick value;
    while (ticks->try_observe(value)) correlator_.on_tick(value);
  }
  void observe_intents() {
    if (!intents) return;
    live::OrderIntent value;
    while (intents->try_observe(value)) correlator_.on_intent(value);
  }
  void observe_risk() {
    if (!risk) return;
    live::RiskDecision value;
    while (risk->try_observe(value)) correlator_.on_risk(value);
  }
  void observe_events() {
    if (!events) return;
    live::OrderEvent value;
    while (events->try_observe(value)) correlator_.on_order_event(value);
  }

  correlate::Correlator& correlator_;
  std::unique_ptr<observer::ReadOnlyShmObserver<live::NormalizedTick>> ticks;
  std::unique_ptr<observer::ReadOnlyShmObserver<live::OrderIntent>> intents;
  std::unique_ptr<observer::ReadOnlyShmObserver<live::RiskDecision>> risk;
  std::unique_ptr<observer::ReadOnlyShmObserver<live::OrderEvent>> events;
  std::int64_t next_retry_ns_{0};
  std::uint64_t open_failures_{0};
};

class Runtime {
 public:
  explicit Runtime(const Options& options)
      : options_(options), correlator_(window_), observers_(correlator_) {}

  ~Runtime() {
    if (kernel_send_link_) bpf_link__destroy(kernel_send_link_);
    if (ring_) ring_buffer__free(ring_);
    if (tx_attached_) {
      tx_tc_.prog_fd = 0;
      bpf_tc_detach(&tx_hook_, &tx_tc_);
    }
    if (rx_attached_) {
      rx_tc_.prog_fd = 0;
      bpf_tc_detach(&rx_hook_, &rx_tc_);
    }
    if (hook_created_) {
      bpf_tc_hook_destroy(&tc_hook_);
    }
    if (object_) bpf_object__close(object_);
  }

  void run() {
    open_and_attach();
    const std::int64_t interval = static_cast<std::int64_t>(options_.interval_ms) * 1'000'000LL;
    std::int64_t next_report = now_ns() + interval;
    std::int64_t next_poll = 0;
    while (!stopping.load(std::memory_order_relaxed)) {
      const int polled = ring_buffer__poll(ring_, 20);
      if (failure_) std::rethrow_exception(failure_);
      if (polled < 0 && polled != -EINTR)
        throw std::runtime_error("ring_buffer__poll failed with " + std::to_string(polled));
      const std::int64_t now = now_ns();
      if (options_.observe_shm) observers_.poll(now);
      if (now >= next_poll) {
        for (auto& [key, flow] : flows_) flow.poll(static_cast<std::uint64_t>(now));
        correlator_.poll(now);
        next_poll = now + 50'000'000LL;
      }
      if (now >= next_report) {
        report(now);
        next_report = now + interval;
      }
    }
    report(now_ns());
    report(now_ns(), true);
  }

 private:
  static int libbpf_log(enum libbpf_print_level level, const char* format, va_list args) {
    if (level == LIBBPF_DEBUG) return 0;
    return vfprintf(stderr, format, args);
  }

  void open_and_attach() {
    libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
    libbpf_set_print(libbpf_log);
    object_ = bpf_object__open_file(options_.object_path.c_str(), nullptr);
    const long open_error = libbpf_get_error(object_);
    if (open_error) {
      object_ = nullptr;
      throw std::runtime_error("bpf_object__open_file " + options_.object_path + ": " +
                               std::strerror(static_cast<int>(-open_error)));
    }
    if (bpf_object__load(object_) != 0)
      throw std::runtime_error("bpf_object__load failed; BTF, CAP_BPF/CAP_SYS_ADMIN and kernel verifier are required");
    bpf_program* kernel_send =
        bpf_object__find_program_by_name(object_, "on_tcp_sendmsg");
    if (!kernel_send) throw std::runtime_error("tcp_sendmsg BPF program is missing");
    kernel_send_link_ = bpf_program__attach_kprobe(kernel_send, false, "tcp_sendmsg");
    const long kernel_send_error = libbpf_get_error(kernel_send_link_);
    if (kernel_send_error) {
      kernel_send_link_ = nullptr;
      throw std::runtime_error("attach tcp_sendmsg kprobe: " +
                               std::to_string(kernel_send_error));
    }

    capture_config filter_config{};
    filter_config.md = make_filter(options_.md, options_.md_local);
    filter_config.td = make_filter(options_.td, options_.td_local);
    const std::uint32_t key = 0;
    bpf_map* config_map = bpf_object__find_map_by_name(object_, "config_map");
    bpf_map* events = bpf_object__find_map_by_name(object_, "events");
    dropped_ = bpf_object__find_map_by_name(object_, "dropped_map");
    if (!config_map || !events || !dropped_) throw std::runtime_error("required BPF maps are missing");
    if (bpf_map_update_elem(bpf_map__fd(config_map), &key, &filter_config, BPF_ANY) != 0)
      throw std::runtime_error(std::string("bpf_map_update_elem(config): ") + std::strerror(errno));

    const unsigned int ifindex = ::if_nametoindex(options_.ifname.c_str());
    if (ifindex == 0) throw std::runtime_error("unknown capture interface: " + options_.ifname);
    bpf_program* rx = bpf_object__find_program_by_name(object_, "on_tc_ingress");
    bpf_program* tx = bpf_object__find_program_by_name(object_, "on_tc_egress");
    if (!rx || !tx) throw std::runtime_error("required TC programs are missing");

    tc_hook_.sz = sizeof(tc_hook_);
    tc_hook_.ifindex = static_cast<int>(ifindex);
    tc_hook_.attach_point = static_cast<bpf_tc_attach_point>(BPF_TC_INGRESS | BPF_TC_EGRESS);
    int attach_error = bpf_tc_hook_create(&tc_hook_);
    if (attach_error == -EEXIST) {
      hook_created_ = false;
    } else if (attach_error < 0) {
      throw std::runtime_error("create clsact hook: " + std::to_string(attach_error));
    } else {
      hook_created_ = true;
    }

    rx_hook_.sz = sizeof(rx_hook_);
    rx_hook_.ifindex = static_cast<int>(ifindex);
    rx_hook_.attach_point = BPF_TC_INGRESS;
    tx_hook_.sz = sizeof(tx_hook_);
    tx_hook_.ifindex = static_cast<int>(ifindex);
    tx_hook_.attach_point = BPF_TC_EGRESS;

    rx_tc_.sz = sizeof(rx_tc_);
    rx_tc_.flags = 0;
    rx_tc_.handle = 1;
    rx_tc_.priority = 1;
    bpf_tc_detach(&rx_hook_, &rx_tc_);
    rx_tc_.prog_fd = bpf_program__fd(rx);
    attach_error = bpf_tc_attach(&rx_hook_, &rx_tc_);
    if (attach_error < 0) throw std::runtime_error("attach TC ingress: " + std::to_string(attach_error));
    rx_attached_ = true;

    tx_tc_.sz = sizeof(tx_tc_);
    tx_tc_.flags = 0;
    tx_tc_.handle = 2;
    tx_tc_.priority = 2;
    bpf_tc_detach(&tx_hook_, &tx_tc_);
    tx_tc_.prog_fd = bpf_program__fd(tx);
    attach_error = bpf_tc_attach(&tx_hook_, &tx_tc_);
    if (attach_error < 0) throw std::runtime_error("attach TC egress: " + std::to_string(attach_error));
    tx_attached_ = true;
    ring_ = ring_buffer__new(bpf_map__fd(events), &Runtime::on_event, this, nullptr);
    long error = libbpf_get_error(ring_);
    if (error) {
      ring_ = nullptr;
      throw std::runtime_error("ring_buffer__new: " + std::to_string(error));
    }
  }

  static int on_event(void* context, void* data, std::size_t bytes) {
    auto& self = *static_cast<Runtime*>(context);
    try {
      if (bytes == sizeof(kernel_send_event)) {
        self.handle_kernel_send(*static_cast<const kernel_send_event*>(data));
        return 0;
      }
      self.handle_packet(data, bytes);
      return 0;
    } catch (...) {
      self.failure_ = std::current_exception();
      return -1;
    }
  }

  void handle_kernel_send(const kernel_send_event& event) {
    if ((event.family != 4 && event.family != 6) || event.bytes == 0) {
      ++invalid_events_;
      return;
    }
    FlowKey key{};
    std::copy(event.src_addr, event.src_addr + 16, key.source.begin());
    std::copy(event.dst_addr, event.dst_addr + 16, key.destination.begin());
    key.source_port = event.src_port;
    key.destination_port = event.dst_port;
    key.direction = PACKET_DIRECTION_TD_TX;
    key.family = event.family;
    auto& pending = kernel_sends_[key];
    constexpr std::size_t kMaxPendingSends = 64;
    if (pending.size() == kMaxPendingSends) {
      pending.pop_front();
      ++kernel_send_dropped_;
    }
    pending.push_back(static_cast<std::int64_t>(event.mono_ns));
    ++kernel_send_events_;
  }

  std::optional<std::int64_t> take_kernel_send(const FlowKey& key,
                                                std::int64_t network_tx_mono_ns) {
    const auto found = kernel_sends_.find(key);
    if (found == kernel_sends_.end()) return std::nullopt;
    auto& pending = found->second;
    auto match = pending.end();
    for (auto candidate = pending.begin(); candidate != pending.end(); ++candidate) {
      if (*candidate <= network_tx_mono_ns) {
        match = candidate;
      } else {
        break;
      }
    }
    if (match == pending.end()) return std::nullopt;
    const std::int64_t result = *match;
    pending.erase(pending.begin(), std::next(match));
    if (pending.empty()) kernel_sends_.erase(found);
    return result;
  }

  void handle_packet(void* data, std::size_t bytes) {
    if (bytes != sizeof(packet_event)) {
      ++invalid_events_;
      return;
    }
    const auto& event = *static_cast<const packet_event*>(data);
    // #region debug-point FID:packet-and-frame
    ++network_packets_;
    network_payload_bytes_ += event.payload_len;
    if (event.direction == PACKET_DIRECTION_MD_RX) {
      ++md_packets_;
    } else if (event.direction == PACKET_DIRECTION_TD_TX) {
      ++td_packets_;
    }
    last_direction_ = event.direction;
    last_payload_len_ = event.payload_len;
    last_payload_prefix_ = 0;
    for (std::size_t i = 0; i < 8 && i < event.payload_len; ++i)
      last_payload_prefix_ = (last_payload_prefix_ << 8) | event.payload[i];
    if (event.payload_len >= 32 && (event.direction == PACKET_DIRECTION_MD_RX ||
                                    event.direction == PACKET_DIRECTION_TD_TX)) {
      auto& prefixes = event.direction == PACKET_DIRECTION_MD_RX ? last_md_prefixes_
                                                                 : last_td_prefixes_;
      prefixes.fill(0);
      for (std::size_t i = 0; i < 32; ++i)
        prefixes[i / 8] = (prefixes[i / 8] << 8) | event.payload[i];
      if (event.direction == PACKET_DIRECTION_MD_RX) {
        last_md_payload_len_ = event.payload_len;
      } else {
        last_td_payload_len_ = event.payload_len;
      }
    }
    // #endregion
    if ((event.direction != PACKET_DIRECTION_MD_RX &&
         event.direction != PACKET_DIRECTION_TD_TX) ||
        event.payload_len == 0 || event.payload_len > PACKET_PAYLOAD_CAP ||
        event.wire_payload_len < event.payload_len ||
        (event.family != 4 && event.family != 6)) {
      ++invalid_events_;
      return;
    }
    FlowKey key{};
    std::copy(event.src_addr, event.src_addr + 16, key.source.begin());
    std::copy(event.dst_addr, event.dst_addr + 16, key.destination.begin());
    key.source_port = event.src_port;
    key.destination_port = event.dst_port;
    key.direction = event.direction;
    key.family = event.family;
    const auto encoding = event.direction == PACKET_DIRECTION_MD_RX
                              ? ctpwire::Encoding::NullRun
                              : ctpwire::Encoding::Plain;
    auto [found, inserted] = flows_.try_emplace(
        key, encoding, static_cast<std::uint64_t>(options_.gap_timeout_ms) * 1'000'000ULL);
    auto messages = found->second.push(
        event.seq, event.mono_ns,
        ctpwire::View(event.payload, event.payload_len), event.wire_payload_len);
    // #region debug-point FID:message
    flow_messages_ += messages.size();
    if (event.direction == PACKET_DIRECTION_MD_RX) {
      md_messages_ += messages.size();
    } else if (event.direction == PACKET_DIRECTION_TD_TX) {
      td_messages_ += messages.size();
    }
    // #endregion
    const bool has_depth = event.direction == PACKET_DIRECTION_MD_RX &&
                           std::any_of(messages.begin(), messages.end(), [](const auto& network) {
                             return network.message.fid() == ctpwire::kDepthMarketDataFid &&
                                    ctpwire::parse_depth_market_data(network.message).has_value();
                           });
    for (auto& network : messages) {
      // #region debug-point FID:identity
      last_fid_ = network.message.fid();
      last_declared_struct_bytes_ = network.message.declared_struct_bytes();
      last_decoded_bytes_ = network.message.decoded.size();
      if (network.message.fid() == ctpwire::kDepthMarketDataFid) {
        ++depth_fid_messages_;
      } else if (network.message.fid() == ctpwire::kInputOrderFid) {
        ++order_fid_messages_;
      } else {
        ++other_fid_messages_;
      }
      // #endregion
      if (network.mono_ns == 0) {
        ++parse_unmatched_;
        continue;
      }
      if (event.direction == PACKET_DIRECTION_MD_RX &&
          network.message.fid() == ctpwire::kDepthMarketDataFid) {
        auto tick = ctpwire::parse_depth_market_data(network.message);
        if (!tick) {
          ++parse_unmatched_;
          continue;
        }
        correlator_.on_network_tick(*tick, static_cast<std::int64_t>(network.mono_ns));
      } else if (event.direction == PACKET_DIRECTION_TD_TX &&
                 (network.message.fid() == ctpwire::kInputOrderFid ||
                  (network.message.fid() == ctpwire::kOrderRefFid &&
                   network.message.content_length > ctpwire::kFtdcTidBytes))) {
        auto order = ctpwire::parse_input_order(network.message);
        if (!order) {
          ++parse_unmatched_;
          continue;
        }
        correlator_.on_network_order(
            *order, static_cast<std::int64_t>(network.mono_ns),
            take_kernel_send(key, static_cast<std::int64_t>(network.mono_ns)));
      } else {
        if (event.direction == PACKET_DIRECTION_TD_TX) {
          const auto payload = network.message.payload();
          correlator_.on_td_content(
              static_cast<std::int64_t>(network.mono_ns),
              std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
          continue;
        }
        const auto text = exact_leaf_text(network.message.payload());
        if (text && event.direction == PACKET_DIRECTION_MD_RX && !has_depth)
          correlator_.on_md_content(static_cast<std::int64_t>(network.mono_ns), *text);
      }
    }
  }

  capture_dropped kernel_counters() const {
    capture_dropped value{};
    if (!dropped_) return value;
    const std::uint32_t key = 0;
    if (bpf_map_lookup_elem(bpf_map__fd(dropped_), &key, &value) != 0) return {};
    return value;
  }

  void report(std::int64_t now, bool cumulative = false) {
    if (!cumulative) total_window_.merge(window_);
    auto counters = correlator_.counters();
    ctpwire::FlowStats total{};
    for (const auto& [key, flow] : flows_) {
      const auto& value = flow.stats();
      total.reassembly_gap += value.reassembly_gap;
      total.reassembly_timeout += value.reassembly_timeout;
      total.out_of_order += value.out_of_order;
      total.overlap += value.overlap;
      total.pending_dropped += value.pending_dropped;
      total.truncated += value.truncated;
      total.parse_errors += value.parse_errors;
      total.resyncs += value.resyncs;
      total.compression_fallback += value.compression_fallback;
    }
    const capture_dropped kernel = kernel_counters();
    counters["dropped"] = kernel.ring_reserve_failed + kernel.read_failed + total.pending_dropped;
    counters["reassembly_gap"] = total.reassembly_gap;
    counters["parse_unmatched"] = parse_unmatched_ + total.parse_errors;
    counters["ring_dropped"] = kernel.ring_reserve_failed;
    counters["kernel_read_dropped"] = kernel.read_failed;
    counters["nonlinear_truncated"] = kernel.nonlinear_truncated;
    counters["reassembly_timeout"] = total.reassembly_timeout;
    counters["out_of_order"] = total.out_of_order;
    counters["retransmission_overlap"] = total.overlap;
    counters["truncated_payload"] = total.truncated;
    counters["resync"] = total.resyncs;
    counters["compression_fallback"] = total.compression_fallback;
    counters["invalid_events"] = invalid_events_;
    counters["observer_overrun"] = observers_.overrun();
    counters["observer_open_failures"] = observers_.open_failures();
    counters["active_flows"] = flows_.size();
    counters["kernel_send_events"] = kernel_send_events_;
    counters["kernel_send_dropped"] = kernel_send_dropped_;
    // #region debug-point A/B/C:runtime-diagnostics
    observers_.debug_counters(counters);
    counters["debug_reader_rejected"] = kernel.reader_rejected;
    counters["debug_payload_unavailable"] = kernel.payload_unavailable;
    counters["debug_read_bounds_failed"] = kernel.read_bounds_failed;
    counters["debug_read_probe_failed"] = kernel.read_probe_failed;
    counters["debug_last_offset"] = kernel.last_offset;
    counters["debug_last_bytes"] = kernel.last_bytes;
    counters["debug_last_linear_bytes"] = kernel.last_linear_bytes;
    counters["debug_last_data_offset"] = kernel.last_data_offset;
    counters["debug_last_network_header"] = kernel.last_network_header;
    counters["debug_last_tail"] = kernel.last_tail;
    counters["debug_last_helper_errno"] = kernel.last_helper_errno;
    counters["debug_pull_attempted"] = kernel.pull_attempted;
    counters["debug_pull_failed"] = kernel.pull_failed;
    counters["debug_last_pull_errno"] = kernel.last_pull_errno;
    counters["debug_network_packets"] = network_packets_;
    counters["debug_network_payload_bytes"] = network_payload_bytes_;
    counters["debug_md_packets"] = md_packets_;
    counters["debug_td_packets"] = td_packets_;
    counters["debug_flow_messages"] = flow_messages_;
    counters["debug_md_messages"] = md_messages_;
    counters["debug_td_messages"] = td_messages_;
    counters["debug_depth_fid_messages"] = depth_fid_messages_;
    counters["debug_order_fid_messages"] = order_fid_messages_;
    counters["debug_other_fid_messages"] = other_fid_messages_;
    counters["debug_last_direction"] = last_direction_;
    counters["debug_last_payload_len"] = last_payload_len_;
    counters["debug_last_payload_prefix"] = last_payload_prefix_;
    counters["debug_last_fid"] = last_fid_;
    counters["debug_last_declared_struct_bytes"] = last_declared_struct_bytes_;
    counters["debug_last_decoded_bytes"] = last_decoded_bytes_;
    counters["debug_last_md_payload_len"] = last_md_payload_len_;
    counters["debug_last_td_payload_len"] = last_td_payload_len_;
    for (std::size_t i = 0; i < last_md_prefixes_.size(); ++i) {
      counters["debug_md_prefix_" + std::to_string(i)] = last_md_prefixes_[i];
      counters["debug_td_prefix_" + std::to_string(i)] = last_td_prefixes_[i];
    }
    // #endregion
    const stats::Window& output_window = cumulative ? total_window_ : window_;
    output_window.write_json(std::cout, static_cast<std::uint64_t>(now), counters,
                             cumulative ? "cumulative" : "window");
    std::cout.flush();
    if (!cumulative) window_.clear();
  }

  Options options_;
  stats::Window window_;
  stats::Window total_window_;
  correlate::Correlator correlator_;
  ObserverSet observers_;
  std::map<FlowKey, ctpwire::FlowParser> flows_;
  bpf_object* object_{nullptr};
  bpf_tc_hook tc_hook_{};
  bpf_tc_hook rx_hook_{};
  bpf_tc_hook tx_hook_{};
  bpf_tc_opts rx_tc_{};
  bpf_tc_opts tx_tc_{};
  bool hook_created_{false};
  bool rx_attached_{false};
  bool tx_attached_{false};
  ring_buffer* ring_{nullptr};
  bpf_link* kernel_send_link_{nullptr};
  bpf_map* dropped_{nullptr};
  std::exception_ptr failure_;
  std::uint64_t parse_unmatched_{0};
  std::uint64_t invalid_events_{0};
  std::map<FlowKey, std::deque<std::int64_t>> kernel_sends_;
  std::uint64_t kernel_send_events_{0};
  std::uint64_t kernel_send_dropped_{0};
  // #region debug-point FID:state
  std::uint64_t network_packets_{0};
  std::uint64_t network_payload_bytes_{0};
  std::uint64_t md_packets_{0};
  std::uint64_t td_packets_{0};
  std::uint64_t flow_messages_{0};
  std::uint64_t md_messages_{0};
  std::uint64_t td_messages_{0};
  std::uint64_t depth_fid_messages_{0};
  std::uint64_t order_fid_messages_{0};
  std::uint64_t other_fid_messages_{0};
  std::uint64_t last_direction_{0};
  std::uint64_t last_payload_len_{0};
  std::uint64_t last_payload_prefix_{0};
  std::uint64_t last_fid_{0};
  std::uint64_t last_declared_struct_bytes_{0};
  std::uint64_t last_decoded_bytes_{0};
  std::array<std::uint64_t, 4> last_md_prefixes_{};
  std::array<std::uint64_t, 4> last_td_prefixes_{};
  std::uint64_t last_md_payload_len_{0};
  std::uint64_t last_td_payload_len_{0};
  // #endregion
};

int run(int argc, char** argv) {
  const Options options = parse_options(argc, argv);
  struct sigaction action {};
  action.sa_handler = on_signal;
  sigemptyset(&action.sa_mask);
  if (::sigaction(SIGINT, &action, nullptr) != 0 ||
      ::sigaction(SIGTERM, &action, nullptr) != 0)
    throw std::runtime_error("sigaction failed");
  Runtime runtime(options);
  runtime.run();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "latency_collector: " << error.what() << '\n';
    return 2;
  }
}
