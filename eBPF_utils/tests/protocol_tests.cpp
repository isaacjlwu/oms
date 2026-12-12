#include "ctp_protocol.h"
#include "correlation.h"
#include "flow_parser.h"
#include "latency_stats.h"

#include <array>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using ctpwire::Bytes;
using ctpwire::View;

void check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void put16(Bytes& bytes, std::size_t offset, std::uint16_t value) {
  bytes[offset] = static_cast<std::uint8_t>(value >> 8);
  bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void put32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
  bytes[offset] = static_cast<std::uint8_t>(value >> 24);
  bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16);
  bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8);
  bytes[offset + 3] = static_cast<std::uint8_t>(value);
}

void put_double(Bytes& bytes, std::size_t offset, double value) {
  std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
  for (int i = 7; i >= 0; --i) {
    bytes[offset + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(bits);
    bits >>= 8;
  }
}

Bytes depth_payload(std::size_t length, const std::string& instrument, double last) {
  check(length == 432 || length == 532, "test depth layout length");
  Bytes payload(length, 0);
  std::copy(instrument.begin(), instrument.end(), payload.begin() + 354);
  put_double(payload, 80, last);
  put32(payload, 136, 12345);
  put_double(payload, 217, last - 1);
  put32(payload, 225, 7);
  put_double(payload, 229, last + 1);
  put32(payload, 237, 9);
  return payload;
}

Bytes order_payload(const std::string& ref) {
  Bytes payload(392, 0);
  std::copy(ref.begin(), ref.end(), payload.begin() + 55);
  return payload;
}

Bytes ftdc_body(const Bytes& payload, std::uint16_t fid, std::uint32_t request_id) {
  Bytes body(26 + payload.size(), 0);
  body[0] = 1;
  body[1] = 1;
  body[2] = 12;
  body[3] = 'L';
  put16(body, 4, 1);
  put32(body, 6, 3);
  put32(body, 10, 1);
  put16(body, 14, 1);
  put16(body, 16, static_cast<std::uint16_t>(payload.size() + 4));
  put32(body, 18, request_id);
  put32(body, 22, (static_cast<std::uint32_t>(fid) << 16) |
                      static_cast<std::uint16_t>(payload.size()));
  std::copy(payload.begin(), payload.end(), body.begin() + 26);
  return body;
}

Bytes null_run_encode(View input, std::size_t clear_prefix = 8) {
  Bytes output(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(clear_prefix));
  std::size_t cursor = clear_prefix;
  while (cursor < input.size()) {
    if (input[cursor] == 0) {
      std::size_t count = 0;
      while (cursor < input.size() && input[cursor] == 0 && count < 15) {
        ++cursor;
        ++count;
      }
      output.push_back(static_cast<std::uint8_t>(0xe0U + count));
      continue;
    }
    const std::uint8_t value = input[cursor++];
    if ((value & 0xf0U) == 0xe0U) output.push_back(0xe0);
    output.push_back(value);
  }
  return output;
}

Bytes ftd_frame(const Bytes& body, bool compressed, bool with_extension = false) {
  const Bytes encoded = compressed ? null_run_encode(body) : body;
  const std::size_t extension_bytes = with_extension ? 2 : 0;
  Bytes frame(4 + extension_bytes + encoded.size(), 0);
  frame[0] = compressed ? 2 : 1;
  frame[1] = static_cast<std::uint8_t>(extension_bytes);
  put16(frame, 2, static_cast<std::uint16_t>(encoded.size()));
  if (with_extension) frame[4] = 1;
  std::copy(encoded.begin(), encoded.end(), frame.begin() + static_cast<std::ptrdiff_t>(4 + extension_bytes));
  return frame;
}

Bytes tlv(std::uint16_t fid, const Bytes& payload = {}) {
  Bytes bytes(4 + payload.size(), 0);
  put16(bytes, 0, fid);
  put16(bytes, 2, static_cast<std::uint16_t>(payload.size()));
  std::copy(payload.begin(), payload.end(), bytes.begin() + 4);
  return bytes;
}

void append(Bytes& destination, const Bytes& source) {
  destination.insert(destination.end(), source.begin(), source.end());
}

void append_scalar_field(Bytes& fields, std::uint16_t fid, const Bytes& value) {
  append(fields, tlv(fid));
  append(fields, tlv(0, value));
}

Bytes scalar_depth_fields(const std::string& instrument, double last, double bid, double ask,
                          std::uint32_t bid_volume, std::uint32_t ask_volume) {
  Bytes result;
  append_scalar_field(result, 0x0416, Bytes(instrument.begin(), instrument.end()));
  Bytes double_value(8);
  put_double(double_value, 0, last);
  append_scalar_field(result, 0x0417, double_value);
  put_double(double_value, 0, bid);
  append_scalar_field(result, 0x043b, double_value);
  put_double(double_value, 0, ask);
  append_scalar_field(result, 0x043c, double_value);
  Bytes int_value(4);
  put32(int_value, 0, bid_volume);
  append_scalar_field(result, 0x044b, int_value);
  put32(int_value, 0, ask_volume);
  append_scalar_field(result, 0x044c, int_value);
  return result;
}

void test_null_run() {
  Bytes input{1, 3, 12, 76, 0, 0, 0, 0, 0xe1, 'A', 0xe0, 0xec, 0xef};
  Bytes output;
  check(ctpwire::decode_null_run(input, output), "NULL-run literal decode");
  const Bytes expected{1, 3, 12, 76, 0, 0, 0, 0, 0, 'A', 0xec,
                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  check(output == expected, "NULL-run literal bytes");
  check(!ctpwire::decode_null_run(Bytes{1, 2, 3, 4, 5, 6, 7, 8, 0xe0}, output),
        "truncated escape must fail");
  check(!ctpwire::decode_null_run(Bytes{1, 2, 3, 4, 5, 6, 7, 8, 0xe0, 1}, output),
        "invalid escaped byte must fail");
  check(!ctpwire::decode_null_run(Bytes{1, 2, 3, 4, 5, 6, 7, 8, 0xef}, output, 8, 10),
        "decoded output bound must be enforced");
  const Bytes original = ftdc_body(depth_payload(532, "rb2705", 3501.5), 0x0012, 7);
  const Bytes encoded = null_run_encode(original);
  check(ctpwire::decode_null_run(encoded, output) && output == original,
        "NULL-run FTDC round trip");
}

void test_depth_layouts_and_order() {
  for (const std::size_t length : {std::size_t{432}, std::size_t{532}}) {
    const Bytes frame = ftd_frame(ftdc_body(depth_payload(length, "IF2506", 4000.25), 0x0012, 8),
                                  true, true);
    auto parsed_frame = ctpwire::parse_ftd_frame(frame);
    check(parsed_frame && parsed_frame->extension_length == 2, "FTD 16-bit length and extension");
    auto message = ctpwire::parse_ftdc(*parsed_frame, ctpwire::Encoding::NullRun);
    check(message && message->fid() == 0x0012, "FTDC depth FID");
    auto depth = ctpwire::parse_depth_market_data(*message);
    check(depth.has_value(), "depth field locator");
    if (depth->instrument != "IF2506" || depth->last_price != 4000.25 ||
        depth->bid_price != 3999.25 || depth->ask_price != 4001.25 ||
        depth->volume != 12345 || depth->bid_volume != 7 || depth->ask_volume != 9) {
      std::cerr << std::boolalpha << "comparisons instrument=" << (depth->instrument == "IF2506")
                << " last=" << (depth->last_price == 4000.25)
                << " bid=" << (depth->bid_price == 3999.25)
                << " ask=" << (depth->ask_price == 4001.25)
                << " volume=" << (depth->volume == 12345)
                << " bidvol=" << (depth->bid_volume == 7)
                << " askvol=" << (depth->ask_volume == 9)
                << " instrument_size=" << depth->instrument.size() << '\n';
      std::cerr << "depth mismatch length=" << length << " instrument=" << depth->instrument
                << " last=" << depth->last_price << " bid=" << depth->bid_price
                << " ask=" << depth->ask_price << " volume=" << depth->volume
                << " bid_volume=" << depth->bid_volume << " ask_volume=" << depth->ask_volume << '\n';
      throw std::runtime_error("network-order depth fields");
    }
  }
  const Bytes order_body = ftdc_body(order_payload("000000000042"), 0x0400, 77);
  const Bytes order_wire = ftd_frame(order_body, false);
  auto order_frame = ctpwire::parse_ftd_frame(order_wire);
  check(order_frame.has_value(), "plain order FTD frame");
  auto order_message = ctpwire::parse_ftdc(*order_frame, ctpwire::Encoding::Plain);
  if (!order_message) {
    std::cerr << "order wire=" << order_wire.size() << " body=" << order_frame->body.size()
              << " decoded=" << order_body.size() << " version=" << unsigned(order_body[0])
              << " chain=" << order_body[3] << " content=" << ctpwire::read_be16(order_body, 16)
                << " count=" << ctpwire::read_be16(order_body, 14) << '\n';
  }
  check(order_message.has_value(), "plain order FTDC message");
  auto order = ctpwire::parse_input_order(*order_message);
  check(order.has_value(), "OrderRef field locator");
  if (order->order_ref != "000000000042" || order->request_id != 77) {
    std::cerr << "order ref size=" << order->order_ref.size() << " value=" << order->order_ref
              << " request=" << order->request_id << '\n';
    throw std::runtime_error("OrderRef and request id");
  }
  auto invalid = depth_payload(532, "IF2506", 1);
  invalid[354] = 0;
  check(!ctpwire::locate_depth_market_data(invalid, 532), "empty instrument rejected");
  check(!ctpwire::locate_depth_market_data(depth_payload(532, "IF2506", 1), 432),
        "declared length mismatch rejected");
}

void test_tts_tlv() {
  Bytes order_body = tlv(0x03f1);
  append(order_body, tlv(0, tlv(0x03f0)));
  append(order_body, tlv(0x0400, order_payload("000000000042")));
  const Bytes order_wire = ftd_frame(order_body, false);
  ctpwire::FlowParser orders(ctpwire::Encoding::Plain);
  auto messages = orders.push(100, 1000, order_wire,
                              static_cast<std::uint32_t>(order_wire.size()));
  check(!messages.empty() && messages[0].mono_ns == 1000,
        "TTS nested TLV order frame");
  auto order_message = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
    return message.message.fid() == ctpwire::kInputOrderFid;
  });
  check(order_message != messages.end(), "TTS order field is present");
  auto order = ctpwire::parse_input_order(order_message->message);
  check(order && order->order_ref == "000000000042" && order->declared_struct_bytes == 392,
        "TTS InputOrder FID and packed struct length");

  Bytes scalar_fields;
  append(scalar_fields, tlv(0x0416));
  const std::string scalar_instrument = "rb2705";
  append(scalar_fields, tlv(0, Bytes(scalar_instrument.begin(), scalar_instrument.end())));
  append(scalar_fields, tlv(ctpwire::kOrderRefFid));
  const std::string scalar_ref = "7";
  append(scalar_fields, tlv(0, Bytes(scalar_ref.begin(), scalar_ref.end())));
  append(scalar_fields, tlv(0x077d));
  const std::string other_numeric = "1";
  append(scalar_fields, tlv(0, Bytes(other_numeric.begin(), other_numeric.end())));
  Bytes scalar_body = tlv(0x03f1);
  append(scalar_body, tlv(0, scalar_fields));
  const Bytes scalar_wire = ftd_frame(scalar_body, false);
  ctpwire::FlowParser scalar_orders(ctpwire::Encoding::Plain);
  check(scalar_orders.push(500, 5000, View(scalar_wire).first(11), 11).empty(),
        "split scalar order prefix waits");
  messages = scalar_orders.push(511, 6000, View(scalar_wire).subspan(11),
                                static_cast<std::uint32_t>(scalar_wire.size() - 11));
  auto scalar_message = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
    return message.message.fid() == ctpwire::kOrderRefFid && !message.message.payload().empty();
  });
  check(scalar_message != messages.end() && scalar_message->mono_ns == 5000,
        "scalar OrderRef inherits the FTD frame timestamp");
  auto scalar_order = ctpwire::parse_input_order(scalar_message->message);
  check(scalar_order && scalar_order->order_ref == scalar_ref,
        "TTS scalar OrderRef marker and short value");
  check(std::none_of(messages.begin(), messages.end(), [](const auto& message) {
          return message.message.fid() == 0x077d && ctpwire::parse_input_order(message.message);
        }),
        "other numeric scalar fields are not OrderRef");

  Bytes depth_body = tlv(0x03f1);
  append(depth_body, tlv(0, tlv(0x0012, depth_payload(532, "rb2705", 3501.5))));
  const Bytes depth_wire = ftd_frame(depth_body, true);
  ctpwire::FlowParser depths(ctpwire::Encoding::NullRun);
  messages = depths.push(200, 2000, depth_wire,
                         static_cast<std::uint32_t>(depth_wire.size()));
  check(!messages.empty() && messages[0].mono_ns == 2000,
        "compressed TTS nested TLV depth frame");
  auto depth_message = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
    return message.message.fid() == ctpwire::kDepthMarketDataFid;
  });
  check(depth_message != messages.end(), "TTS depth field is present");
  auto depth = ctpwire::parse_depth_market_data(depth_message->message);
  check(depth && depth->instrument == "rb2705" && depth->last_price == 3501.5,
        "TTS DepthMarketData FID and fields");

  const Bytes scalar_depth_body = tlv(0, scalar_depth_fields("rb2705", 3502.5, 3501.5, 3503.5, 17, 19));
  const Bytes scalar_depth_wire = ftd_frame(scalar_depth_body, false);
  ctpwire::FlowParser scalar_depths(ctpwire::Encoding::NullRun);
  messages = scalar_depths.push(300, 3000, scalar_depth_wire,
                                static_cast<std::uint32_t>(scalar_depth_wire.size()));
  const auto scalar_depth_count = std::count_if(messages.begin(), messages.end(), [](const auto& message) {
    return ctpwire::parse_depth_market_data(message.message).has_value();
  });
  if (scalar_depth_count != 1) {
    std::cerr << "scalar depth count=" << scalar_depth_count << " messages=" << messages.size() << " fids=";
    for (const auto& message : messages)
      std::cerr << std::hex << message.message.fid() << ':' << message.message.payload().size() << ' ';
    std::cerr << std::dec << '\n';
  }
  check(scalar_depth_count == 1, "TTS scalar depth produces one exact message");
  const auto scalar_depth_message = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
    return ctpwire::parse_depth_market_data(message.message).has_value();
  });
  depth = ctpwire::parse_depth_market_data(scalar_depth_message->message);
  check(depth && depth->instrument == "rb2705" && depth->last_price == 3502.5 &&
            depth->bid_price == 3501.5 && depth->ask_price == 3503.5 &&
            depth->bid_volume == 17 && depth->ask_volume == 19,
        "TTS scalar depth preserves exact correlation fields");

  Bytes duplicate_depth_fields = scalar_depth_fields("rb2705", 3502.5, 3501.5, 3503.5, 17, 19);
  Bytes duplicate_last(8);
  put_double(duplicate_last, 0, 3504.5);
  append_scalar_field(duplicate_depth_fields, 0x0417, duplicate_last);
  const Bytes duplicate_depth_body = tlv(0, duplicate_depth_fields);
  auto duplicate_frame = ctpwire::parse_ftd_frame(ftd_frame(duplicate_depth_body, false));
  check(duplicate_frame.has_value(), "duplicate scalar depth frame");
  auto duplicate_tts = ctpwire::parse_tts(*duplicate_frame, ctpwire::Encoding::Plain);
  check(std::none_of(duplicate_tts.messages.begin(), duplicate_tts.messages.end(), [](const auto& message) {
          return ctpwire::parse_depth_market_data(message).has_value();
        }),
        "ambiguous duplicate scalar depth is rejected");

  const std::string real_control_hex =
      "0000009603f100000000002203f0000000000002007403eb0000000000040000000203ec000000000004"
      "0000000003f2000000000064040800000000005c040a0000000000053030303030040b0000000000063030"
      "30303030067c00000000000006910000000000010006920000000000040000000007810000000000000780"
      "000000000000071e000000000000051f00000000000430303030";
  Bytes real_control;
  for (std::size_t i = 0; i < real_control_hex.size(); i += 2)
    real_control.push_back(static_cast<std::uint8_t>(std::stoul(real_control_hex.substr(i, 2), nullptr, 16)));
  auto real_frame = ctpwire::parse_ftd_frame(real_control);
  check(real_frame.has_value(), "captured TTS control frame length");
  auto parsed_control = ctpwire::parse_tts(*real_frame, ctpwire::Encoding::Plain);
  check(parsed_control.recognized &&
            std::none_of(parsed_control.messages.begin(), parsed_control.messages.end(), [](const auto& message) {
              return message.fid() == ctpwire::kDepthMarketDataFid ||
                     message.fid() == ctpwire::kInputOrderFid;
            }),
        "captured nested control TLV is consumed without a false market message");
}

void test_flow_reassembly() {
  const Bytes first = ftd_frame(ftdc_body(depth_payload(532, "rb2705", 3501.5), 0x0012, 1), true);
  ctpwire::FlowParser flow(ctpwire::Encoding::NullRun);
  constexpr std::uint32_t initial = 1000;
  check(flow.push(initial, 100, View(first).first(3), 3).empty(), "partial FTD header waits");
  check(flow.push(initial + 3, 200, View(first).subspan(3, 17), 17).empty(),
        "partial FTDC body waits");
  auto messages = flow.push(initial + 20, 300, View(first).subspan(20),
                            static_cast<std::uint32_t>(first.size() - 20));
  check(messages.size() == 1 && messages[0].mono_ns == 100, "cross-segment frame timestamp");
  check(ctpwire::parse_depth_market_data(messages[0].message)->instrument == "rb2705",
        "cross-segment depth payload");
  const std::uint32_t next = initial + static_cast<std::uint32_t>(first.size());
  check(flow.push(next, 400, View(first), static_cast<std::uint32_t>(first.size())).size() == 1,
        "next frame remains synchronized");
  check(flow.push(next, 450, View(first), static_cast<std::uint32_t>(first.size())).empty() &&
            flow.stats().overlap == 1,
        "retransmission does not duplicate a tick");

  ctpwire::FlowParser control(ctpwire::Encoding::NullRun);
  const Bytes heartbeat{0, 0, 0, 0};
  check(control.push(10, 50, heartbeat, 4).empty() && control.stats().parse_errors == 0,
        "zero-body FTD control frame is ignored");
  check(control.push(14, 60, first, static_cast<std::uint32_t>(first.size())).size() == 1,
        "data frame after control frame");

  ctpwire::FlowParser wrapped(ctpwire::Encoding::NullRun);
  constexpr std::uint32_t wrap_start = std::numeric_limits<std::uint32_t>::max() - 10;
  check(wrapped.push(wrap_start, 700, View(first).first(20), 20).empty(),
        "sequence wrap prefix waits");
  messages = wrapped.push(wrap_start + 20, 800, View(first).subspan(20),
                          static_cast<std::uint32_t>(first.size() - 20));
  check(messages.size() == 1 && messages[0].mono_ns == 700,
        "TCP sequence wrap reassembly");
}

void test_multiple_out_of_order_and_gap() {
  const Bytes one = ftd_frame(ftdc_body(depth_payload(432, "IF2506", 10), 0x0012, 1), true);
  const Bytes two = ftd_frame(ftdc_body(depth_payload(432, "IF2506", 11), 0x0012, 2), true);
  Bytes combined = one;
  combined.insert(combined.end(), two.begin(), two.end());
  ctpwire::FlowParser multiple(ctpwire::Encoding::NullRun);
  auto messages = multiple.push(9000, 500, combined, static_cast<std::uint32_t>(combined.size()));
  check(messages.size() == 2 && messages[0].mono_ns == 500 && messages[1].mono_ns == 500,
        "multiple FTD frames in one TCP segment");

  ctpwire::FlowParser reordered(ctpwire::Encoding::NullRun, 1000);
  check(reordered.push(5000, 1000, View(one).first(30), 30).empty(), "prefix initializes next seq");
  check(reordered.push(5000 + 60, 3000, View(one).subspan(60),
                       static_cast<std::uint32_t>(one.size() - 60)).empty(),
        "out-of-order tail is held");
  check(reordered.stats().reassembly_gap == 1, "gap counted once");
  messages = reordered.push(5030, 2000, View(one).subspan(30, 30), 30);
  check(messages.size() == 1 && messages[0].mono_ns == 1000,
        "gap completion preserves first-byte timestamp");
  check(reordered.stats().out_of_order == 1 && reordered.stats().reassembly_gap == 1,
        "out-of-order diagnostics");

  ctpwire::FlowParser timeout(ctpwire::Encoding::NullRun, 1000);
  check(timeout.push(0, 1000, View(one).first(10), 10).empty(), "timeout prefix initializes flow");
  check(timeout.push(80, 2000, View(one).subspan(10),
                     static_cast<std::uint32_t>(one.size() - 10)).empty(),
        "missing prefix is not parsed as a frame");
  timeout.poll(2999);
  check(timeout.stats().reassembly_timeout == 0, "gap does not expire early");
  timeout.poll(3000);
  check(timeout.stats().reassembly_timeout == 1, "gap timeout resets flow");
  messages = timeout.push(10000, 4000, one, static_cast<std::uint32_t>(one.size()));
  check(messages.size() == 1, "fresh segment recovers after timeout");
  check(timeout.push(20000, 5000, View(one).first(20), 21).empty() &&
            timeout.stats().truncated == 1,
        "truncated capture is a visible gap, not a complete packet");
}

void test_correlation() {
  stats::Window window;
  correlate::Correlator correlator(window);

  ctpwire::DepthMarketData wire_tick;
  wire_tick.instrument = "IF2506";
  wire_tick.last_price = 4000.25;
  wire_tick.bid_price = 3999.25;
  wire_tick.ask_price = 4001.25;
  correlator.on_md_content(1000, wire_tick.instrument);
  correlator.on_network_order(ctpwire::InputOrder{"000000000042", 77}, 2000, 1900);

  live::NormalizedTick tick;
  tick.tick_id = 7;
  tick.instrument_sequence = 1;
  tick.callback_mono_ns = 1100;
  tick.published_mono_ns = 1200;
  tick.last_price = wire_tick.last_price;
  tick.bid_price = wire_tick.bid_price;
  tick.ask_price = wire_tick.ask_price;
  std::copy(wire_tick.instrument.begin(), wire_tick.instrument.end(), tick.instrument);
  correlator.on_tick(tick);

  live::OrderIntent intent;
  intent.tick_id = tick.tick_id;
  intent.instrument_sequence = tick.instrument_sequence;
  intent.order_id = 9;
  intent.market_published_mono_ns = tick.published_mono_ns;
  intent.strategy_read_mono_ns = 1300;
  intent.strategy_published_mono_ns = 1400;
  correlator.on_intent(intent);

  live::RiskDecision risk;
  risk.intent = intent;
  risk.risk_read_mono_ns = 1500;
  risk.risk_published_mono_ns = 1600;
  risk.approved = 1;
  correlator.on_risk(risk);

  live::OrderEvent submitted;
  submitted.tick_id = tick.tick_id;
  submitted.instrument_sequence = tick.instrument_sequence;
  submitted.order_id = intent.order_id;
  submitted.send_enter_mono_ns = 1700;
  submitted.send_return_mono_ns = 2100;
  submitted.type = live::OrderEventType::Submitted;
  const std::string order_ref = "000000000042";
  std::copy(order_ref.begin(), order_ref.end(), submitted.order_ref);
  correlator.on_order_event(submitted);

  check(correlator.counters().at("completed") == 1 &&
            correlator.counters().at("kernel_send_matched") == 1,
        "late network order correlation completes once with kernel send timing");
  check(correlator.counters().at("network_tick_matched") == 1, "network tick matched");
  check(correlator.counters().at("unmatched") == 0, "valid correlation is not unmatched");
  std::ostringstream output;
  window.write_json(output, 3000, correlator.counters());
  const std::string json = output.str();
  constexpr std::array<std::int64_t, static_cast<std::size_t>(stats::Metric::Count)> expected = {
      1000, 100, 100, 100, 100, 400, 100, 100, 100, 300, 200, 100};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    const std::string needle = "\"" + std::string(stats::metric_name(static_cast<stats::Metric>(i))) +
                               "\":{\"count\":1,\"p50\":" + std::to_string(expected[i]);
    check(json.find(needle) != std::string::npos, "correlated metric count and latency");
  }
  correlator.on_order_event(submitted);
  check(json.find("\"send_return_to_network_tx\":{\"count\":1,\"p50\":-100") !=
            std::string::npos &&
            json.find("\"send_return_to_kernel_send\":{\"count\":1,\"p50\":-200") !=
                std::string::npos,
        "send-return diagnostics remain signed");
  check(correlator.counters().at("completed") == 1, "duplicate event does not duplicate samples");

  stats::Window invalid_window;
  correlate::Correlator invalid_correlator(invalid_window);
  invalid_correlator.on_network_tick(wire_tick, 2000);
  invalid_correlator.on_network_order(ctpwire::InputOrder{"000000000042", 77}, 1000);
  tick.tick_id = 8;
  tick.callback_mono_ns = 100;
  tick.published_mono_ns = 200;
  invalid_correlator.on_tick(tick);
  intent.tick_id = tick.tick_id;
  intent.market_published_mono_ns = tick.published_mono_ns;
  intent.strategy_read_mono_ns = 300;
  intent.strategy_published_mono_ns = 400;
  invalid_correlator.on_intent(intent);
  risk.intent = intent;
  risk.risk_read_mono_ns = 500;
  risk.risk_published_mono_ns = 600;
  invalid_correlator.on_risk(risk);
  submitted.tick_id = tick.tick_id;
  submitted.send_enter_mono_ns = 700;
  submitted.send_return_mono_ns = 800;
  invalid_correlator.on_order_event(submitted);
  check(invalid_correlator.counters().at("completed") == 0 &&
            invalid_correlator.counters().at("unmatched") == 1 &&
            invalid_window.invalid_samples() == 1,
        "negative T2O is an invalid unmatched sample");
}

void complete_tick_order(correlate::Correlator& correlator, const live::NormalizedTick& tick,
                         std::int64_t network_tx) {
  live::OrderIntent intent;
  intent.tick_id = tick.tick_id;
  intent.instrument_sequence = tick.instrument_sequence;
  intent.order_id = tick.tick_id;
  intent.market_published_mono_ns = tick.published_mono_ns;
  intent.strategy_read_mono_ns = tick.published_mono_ns + 10;
  intent.strategy_published_mono_ns = tick.published_mono_ns + 20;
  correlator.on_intent(intent);
  live::RiskDecision risk;
  risk.intent = intent;
  risk.risk_read_mono_ns = tick.published_mono_ns + 30;
  risk.risk_published_mono_ns = tick.published_mono_ns + 40;
  risk.approved = 1;
  correlator.on_risk(risk);
  live::OrderEvent submitted;
  submitted.tick_id = tick.tick_id;
  submitted.instrument_sequence = tick.instrument_sequence;
  submitted.order_id = tick.tick_id;
  submitted.send_enter_mono_ns = tick.published_mono_ns + 50;
  submitted.send_return_mono_ns = tick.published_mono_ns + 60;
  submitted.type = live::OrderEventType::Submitted;
  submitted.order_ref[0] = '1';
  correlator.on_order_event(submitted);
  correlator.on_network_order(ctpwire::InputOrder{"1", 0}, network_tx);
}

void test_tick_matching_priority() {
  ctpwire::DepthMarketData wire;
  wire.instrument = "IF2506";
  wire.last_price = 4000.25;
  wire.bid_price = 3999.25;
  wire.ask_price = 4001.25;
  live::NormalizedTick tick;
  tick.tick_id = 1;
  tick.instrument_sequence = 2;
  tick.callback_mono_ns = 1100;
  tick.published_mono_ns = 1150;
  tick.last_price = wire.last_price;
  tick.bid_price = wire.bid_price;
  tick.ask_price = wire.ask_price;
  std::copy(wire.instrument.begin(), wire.instrument.end(), tick.instrument);

  stats::Window network_first_window;
  correlate::Correlator network_first(network_first_window);
  network_first.on_md_content(1000, wire.instrument);
  auto old_wire = wire;
  old_wire.last_price = 3998.25;
  old_wire.bid_price = 3997.25;
  old_wire.ask_price = 3999.25;
  network_first.on_network_tick(old_wire, 900);
  network_first.on_network_tick(wire, 1050);
  network_first.on_tick(tick);
  complete_tick_order(network_first, tick, 2000);
  std::ostringstream network_first_json;
  network_first_window.write_json(network_first_json, 1200, network_first.counters());
  if (network_first.counters().at("network_tick_matched") != 1 ||
      network_first.counters().at("content_tick_matches") != 0 ||
      network_first.counters().at("alignment_mismatch") != 0)
    std::cerr << "network-first correlation: " << network_first_json.str();
  check(network_first.counters().at("network_tick_matched") == 1 &&
            network_first.counters().at("content_tick_matches") == 0 &&
            network_first.counters().at("alignment_mismatch") == 0 &&
            network_first_json.str().find("\"network_rx_to_md_callback\":{\"count\":1,\"p50\":50") !=
                std::string::npos,
        "exact fields beat stale content and repeated-instrument candidates");

  stats::Window business_first_window;
  correlate::Correlator business_first(business_first_window);
  tick.instrument_sequence = 1;
  business_first.on_tick(tick);
  business_first.on_network_tick(wire, 1050);
  complete_tick_order(business_first, tick, 2000);
  std::ostringstream business_first_json;
  business_first_window.write_json(business_first_json, 1200, business_first.counters());
  check(business_first.counters().at("network_tick_matched") == 1 &&
            business_first.counters().at("content_tick_matches") == 0 &&
            business_first_json.str().find("\"network_rx_to_md_callback\":{\"count\":1,\"p50\":50") !=
                std::string::npos,
        "exact correlation works when the business callback is observed first");

  stats::Window fallback_window;
  correlate::Correlator fallback(fallback_window);
  fallback.on_md_content(1000, wire.instrument);
  fallback.on_md_content(1500, wire.instrument);
  fallback.on_md_content(2500, wire.instrument);
  tick.callback_mono_ns = 2000;
  tick.published_mono_ns = 2050;
  fallback.on_tick(tick);
  complete_tick_order(fallback, tick, 3000);
  std::ostringstream fallback_json;
  fallback_window.write_json(fallback_json, 2600, fallback.counters());
  check(fallback.counters().at("content_tick_matches") == 1 &&
            fallback_json.str().find("\"network_rx_to_md_callback\":{\"count\":1,\"p50\":500") !=
                std::string::npos,
        "content fallback selects the latest candidate not after the callback");
}

void test_statistics() {
  stats::Window window;
  for (std::int64_t i = 1; i <= 1000; ++i) window.add(stats::Metric::T2O, i);
  check(!window.add(stats::Metric::T2O, -1) && window.invalid_samples() == 1,
        "negative latency rejected");
  window.add_diagnostic(stats::Diagnostic::SendReturnToNetworkTx, -250);
  std::ostringstream output;
  window.write_json(output, 2000, {});
  check(output.str().find("\"send_return_to_network_tx\":{\"count\":1,\"p50\":-250") !=
            std::string::npos &&
            window.invalid_samples() == 1,
        "signed diagnostics preserve negative values without invalidating latency");
  stats::Window total;
  total.merge(window);
  total.merge(window);
  std::ostringstream total_output;
  total.write_json(total_output, 3000, {}, "cumulative");
  check(total_output.str().find("\"sample_scope\":\"cumulative\"") == 1 &&
            total_output.str().find("\"t2o\":{\"count\":2000") != std::string::npos &&
            total.invalid_samples() == 2,
        "cumulative windows preserve every sample and invalid count");
}

}  // namespace

int main() {
  try {
    test_null_run();
    test_depth_layouts_and_order();
    test_tts_tlv();
    test_flow_reassembly();
    test_multiple_out_of_order_and_gap();
    test_correlation();
    test_tick_matching_priority();
    test_statistics();
    std::cout << "protocol_tests: all tests passed\n";
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << "protocol_tests: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
