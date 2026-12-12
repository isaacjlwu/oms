#include "ctp_protocol.h"
#include "flow_parser.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

std::uint16_t network_u16(const std::uint8_t* data) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) | data[1]);
}

std::uint32_t network_u32(const std::uint8_t* data) {
  return (static_cast<std::uint32_t>(data[0]) << 24) |
         (static_cast<std::uint32_t>(data[1]) << 16) |
         (static_cast<std::uint32_t>(data[2]) << 8) | data[3];
}

std::uint32_t pcap_u32(const std::uint8_t* data, bool little_endian) {
  if (!little_endian) return network_u32(data);
  return static_cast<std::uint32_t>(data[0]) |
         (static_cast<std::uint32_t>(data[1]) << 8) |
         (static_cast<std::uint32_t>(data[2]) << 16) |
         (static_cast<std::uint32_t>(data[3]) << 24);
}

std::vector<std::pair<std::uint64_t, std::string>> read_submissions(const std::string& path) {
  std::ifstream input(path);
  if (!input) throw std::runtime_error("cannot open OMS log: " + path);
  std::vector<std::pair<std::uint64_t, std::string>> result;
  std::string line;
  while (std::getline(input, line)) {
    constexpr std::string_view order_prefix = "send order_id=";
    constexpr std::string_view ref_marker = " submitted=1 order_ref=";
    const auto order_pos = line.find(order_prefix);
    const auto ref_pos = line.find(ref_marker, order_pos == std::string::npos ? 0 : order_pos);
    if (order_pos == std::string::npos || ref_pos == std::string::npos) continue;
    const auto order_begin = order_pos + order_prefix.size();
    const auto order_end = line.find(' ', order_begin);
    const auto ref_begin = ref_pos + ref_marker.size();
    const auto ref_end = line.find(' ', ref_begin);
    if (order_end == std::string::npos) continue;
    result.emplace_back(std::stoull(line.substr(order_begin, order_end - order_begin)),
                        line.substr(ref_begin, ref_end - ref_begin));
  }
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 3 || argc > 5) {
      std::cerr << "usage: pcap_replay PCAP TD_PORT [OMS_LOG] [MD_PORT]\n";
      return 2;
    }
    const std::string pcap_path = argv[1];
    const auto td_port = static_cast<std::uint16_t>(std::stoul(argv[2]));
    const auto md_port = static_cast<std::uint16_t>(argc == 5 ? std::stoul(argv[4]) : 0);
    std::ifstream input(pcap_path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open PCAP: " + pcap_path);
    std::array<std::uint8_t, 24> global{};
    input.read(reinterpret_cast<char*>(global.data()), global.size());
    if (!input) throw std::runtime_error("truncated PCAP global header");
    const bool little_endian = global[0] == 0xd4 || global[0] == 0x4d;
    const bool nanosecond = global[0] == 0x4d ||
                            (global[0] == 0xa1 && global[1] == 0xb2 &&
                             global[2] == 0x3c && global[3] == 0x4d);
    if (!((global[0] == 0xd4 && global[1] == 0xc3 && global[2] == 0xb2 && global[3] == 0xa1) ||
          (global[0] == 0xa1 && global[1] == 0xb2 && global[2] == 0xc3 && global[3] == 0xd4) ||
          (global[0] == 0x4d && global[1] == 0x3c && global[2] == 0xb2 && global[3] == 0xa1) ||
          nanosecond))
      throw std::runtime_error("unsupported PCAP timestamp format");

    ctpwire::FlowParser td_flow(ctpwire::Encoding::Plain);
    ctpwire::FlowParser md_flow(ctpwire::Encoding::NullRun);
    std::vector<std::pair<std::string, std::uint64_t>> orders;
    std::uint64_t td_packets = 0;
    std::uint64_t td_messages = 0;
    std::uint64_t md_packets = 0;
    std::uint64_t md_messages = 0;
    std::uint64_t network_ticks = 0;
    std::uint64_t timestamp_errors = 0;
    std::uint64_t previous_timestamp = 0;
    std::uint64_t previous_md_timestamp = 0;
    for (;;) {
      std::array<std::uint8_t, 16> record{};
      input.read(reinterpret_cast<char*>(record.data()), record.size());
      if (!input) break;
      const auto seconds = pcap_u32(record.data(), little_endian);
      const auto fraction = pcap_u32(record.data() + 4, little_endian);
      const auto captured_bytes = pcap_u32(record.data() + 8, little_endian);
      if (captured_bytes > 16 * 1024 * 1024) throw std::runtime_error("invalid PCAP packet length");
      ctpwire::Bytes packet(captured_bytes);
      input.read(reinterpret_cast<char*>(packet.data()), captured_bytes);
      if (!input) throw std::runtime_error("truncated PCAP packet");
      if (packet.size() < 54 || network_u16(packet.data() + 12) != 0x0800 || packet[23] != 6)
        continue;
      const std::size_t ip_offset = 14;
      const std::size_t ip_bytes = static_cast<std::size_t>(packet[ip_offset] & 0x0fU) * 4;
      if (ip_bytes < 20 || packet.size() < ip_offset + ip_bytes + 20) continue;
      const std::size_t tcp_offset = ip_offset + ip_bytes;
      const std::size_t tcp_bytes = static_cast<std::size_t>(packet[tcp_offset + 12] >> 4) * 4;
      if (tcp_bytes < 20 || packet.size() < tcp_offset + tcp_bytes) continue;
      const bool is_td = network_u16(packet.data() + tcp_offset + 2) == td_port;
      const bool is_md = md_port != 0 && network_u16(packet.data() + tcp_offset) == md_port;
      if (!is_td && !is_md) continue;
      const auto ip_total = static_cast<std::size_t>(network_u16(packet.data() + ip_offset + 2));
      if (ip_total < ip_bytes + tcp_bytes) continue;
      const auto wire_payload = ip_total - ip_bytes - tcp_bytes;
      if (wire_payload == 0) continue;
      const auto available = packet.size() - tcp_offset - tcp_bytes;
      const auto captured_payload = std::min(wire_payload, available);
      const auto sequence = network_u32(packet.data() + tcp_offset + 4);
      const auto timestamp = static_cast<std::uint64_t>(seconds) * 1'000'000'000ULL +
                             static_cast<std::uint64_t>(fraction) * (nanosecond ? 1ULL : 1000ULL);
      auto& flow = is_td ? td_flow : md_flow;
      if (is_td) {
        ++td_packets;
      } else {
        ++md_packets;
      }
      const ctpwire::View payload(packet.data() + tcp_offset + tcp_bytes, captured_payload);
      auto messages = flow.push(sequence, timestamp, payload,
                                static_cast<std::uint32_t>(wire_payload));
      if (is_td) {
        td_messages += messages.size();
      } else {
        md_messages += messages.size();
      }
      for (const auto& message : messages) {
        if (is_md) {
          auto tick = ctpwire::parse_depth_market_data(message.message);
          if (!tick) continue;
          if (message.mono_ns == 0 || message.mono_ns < previous_md_timestamp) ++timestamp_errors;
          previous_md_timestamp = message.mono_ns;
          ++network_ticks;
          continue;
        }
        if (message.message.fid() != ctpwire::kInputOrderFid &&
            message.message.fid() != ctpwire::kOrderRefFid)
          continue;
        auto order = ctpwire::parse_input_order(message.message);
        if (!order) continue;
        if (message.mono_ns == 0 || message.mono_ns < previous_timestamp) ++timestamp_errors;
        previous_timestamp = message.mono_ns;
        orders.emplace_back(std::move(order->order_ref), message.mono_ns);
      }
    }

    std::size_t matched_refs = 0;
    if (argc >= 4) {
      const auto submissions = read_submissions(argv[3]);
      if (orders.size() > submissions.size())
        throw std::runtime_error("PCAP contains more orders than the OMS log");
      for (std::size_t i = 0; i < orders.size(); ++i) {
        if (orders[i].first != submissions[i].second)
          throw std::runtime_error("OrderRef mismatch at replay index " + std::to_string(i));
        ++matched_refs;
      }
      std::cout << "oms_submitted=" << submissions.size() << '\n';
    }
    const auto& stats = td_flow.stats();
    const auto& md_stats = md_flow.stats();
    std::cout << "td_packets=" << td_packets << " td_messages=" << td_messages
              << " network_orders=" << orders.size() << " matched_order_refs=" << matched_refs
              << " md_packets=" << md_packets << " md_messages=" << md_messages
              << " network_ticks=" << network_ticks << " timestamp_errors=" << timestamp_errors << '\n'
              << "reassembly_gap=" << stats.reassembly_gap << " out_of_order=" << stats.out_of_order
              << " retransmission_overlap=" << stats.overlap << " truncated=" << stats.truncated
              << " parse_errors=" << stats.parse_errors << " resync=" << stats.resyncs << '\n'
              << "md_reassembly_gap=" << md_stats.reassembly_gap
              << " md_out_of_order=" << md_stats.out_of_order
              << " md_retransmission_overlap=" << md_stats.overlap
              << " md_truncated=" << md_stats.truncated << " md_parse_errors=" << md_stats.parse_errors
              << " md_resync=" << md_stats.resyncs << '\n'
              << "order_refs=";
    for (std::size_t i = 0; i < orders.size(); ++i) {
      if (i != 0) std::cout << ',';
      std::cout << orders[i].first;
    }
    std::cout << '\n';
    return orders.empty() || (md_port != 0 && network_ticks == 0) || timestamp_errors != 0 ||
                   stats.parse_errors != 0 || md_stats.parse_errors != 0
               ? 1
               : 0;
  } catch (const std::exception& error) {
    std::cerr << "pcap_replay: " << error.what() << '\n';
    return 1;
  }
}
