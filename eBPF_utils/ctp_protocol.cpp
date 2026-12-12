#include "ctp_protocol.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace ctpwire {
namespace {

constexpr std::size_t kDepthLastPrice = 80;
constexpr std::size_t kDepthVolume = 136;
constexpr std::size_t kDepthBidPrice = 217;
constexpr std::size_t kDepthBidVolume = 225;
constexpr std::size_t kDepthAskPrice = 229;
constexpr std::size_t kDepthAskVolume = 237;
constexpr std::size_t kDepthInstrument = 354;
constexpr std::size_t kDepthFixedBytesAfterInstrumentPair = 16;
constexpr std::size_t kInputOrderRef = 55;
constexpr std::size_t kInputOrderRefBytes = 13;
constexpr std::uint16_t kInstrumentFid = 0x0416;
constexpr std::uint16_t kLastPriceFid = 0x0417;
constexpr std::uint16_t kBidPriceFid = 0x043b;
constexpr std::uint16_t kAskPriceFid = 0x043c;
constexpr std::uint16_t kBidVolumeFid = 0x044b;
constexpr std::uint16_t kAskVolumeFid = 0x044c;

bool in_bounds(View bytes, std::size_t offset, std::size_t length) {
  return offset <= bytes.size() && length <= bytes.size() - offset;
}

std::optional<std::string> fixed_string(View bytes, std::size_t offset,
                                        std::size_t length, bool require_nonempty) {
  if (!in_bounds(bytes, offset, length)) return std::nullopt;
  std::size_t used = 0;
  while (used < length && bytes[offset + used] != 0) ++used;
  if (require_nonempty && used == 0) return std::nullopt;
  for (std::size_t i = 0; i < used; ++i) {
    const std::uint8_t value = bytes[offset + i];
    if (value < 0x20 || value > 0x7e) return std::nullopt;
  }
  for (std::size_t i = used; i < length; ++i) {
    if (bytes[offset + i] != 0 && bytes[offset + i] != ' ') return std::nullopt;
  }
  std::string result(reinterpret_cast<const char*>(bytes.data() + offset), used);
  while (!result.empty() && result.back() == ' ') result.pop_back();
  if (require_nonempty && result.empty()) return std::nullopt;
  return result;
}

void write_be32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
  bytes[offset] = static_cast<std::uint8_t>(value >> 24);
  bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16);
  bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8);
  bytes[offset + 3] = static_cast<std::uint8_t>(value);
}

void write_be_double(Bytes& bytes, std::size_t offset, double value) {
  std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
  for (std::size_t i = 0; i < 8; ++i) {
    bytes[offset + 7 - i] = static_cast<std::uint8_t>(bits);
    bits >>= 8;
  }
}

void append_scalar_depth(std::vector<FtdcMessage>& messages, std::size_t first) {
  const FtdcMessage* instrument = nullptr;
  const FtdcMessage* last_price = nullptr;
  const FtdcMessage* bid_price = nullptr;
  const FtdcMessage* ask_price = nullptr;
  const FtdcMessage* bid_volume = nullptr;
  const FtdcMessage* ask_volume = nullptr;
  for (std::size_t i = first; i < messages.size(); ++i) {
    const auto& message = messages[i];
    if (message.fid() == kDepthMarketDataFid && message.content_length != 0 &&
        locate_depth_market_data(message.payload(), message.declared_struct_bytes()))
      return;
    const FtdcMessage** target = nullptr;
    switch (message.fid()) {
      case kInstrumentFid: target = &instrument; break;
      case kLastPriceFid: target = &last_price; break;
      case kBidPriceFid: target = &bid_price; break;
      case kAskPriceFid: target = &ask_price; break;
      case kBidVolumeFid: target = &bid_volume; break;
      case kAskVolumeFid: target = &ask_volume; break;
      default: break;
    }
    if (!target || message.payload().empty()) continue;
    if (*target) return;
    *target = &message;
  }
  if (!instrument || !last_price || !bid_price || !ask_price || !bid_volume || !ask_volume ||
      instrument->payload().empty() || instrument->payload().size() > 80 ||
      last_price->payload().size() != 8 || bid_price->payload().size() != 8 ||
      ask_price->payload().size() != 8 || bid_volume->payload().size() != 4 ||
      ask_volume->payload().size() != 4)
    return;
  const auto symbol = fixed_string(instrument->payload(), 0, instrument->payload().size(), true);
  if (!symbol) return;

  Bytes payload(532, 0);
  std::copy(symbol->begin(), symbol->end(), payload.begin() + kDepthInstrument);
  write_be_double(payload, kDepthLastPrice, read_be_double(last_price->payload(), 0));
  write_be_double(payload, kDepthBidPrice, read_be_double(bid_price->payload(), 0));
  write_be_double(payload, kDepthAskPrice, read_be_double(ask_price->payload(), 0));
  write_be32(payload, kDepthBidVolume, read_be32(bid_volume->payload(), 0));
  write_be32(payload, kDepthAskVolume, read_be32(ask_volume->payload(), 0));
  FtdcMessage message;
  message.data_count = 1;
  message.content_length = static_cast<std::uint16_t>(payload.size() + kFtdcTidBytes);
  message.tid = (static_cast<std::uint32_t>(kDepthMarketDataFid) << 16) |
                static_cast<std::uint32_t>(payload.size());
  message.decoded = std::move(payload);
  messages.push_back(std::move(message));
}

bool walk_tts_fields(View bytes, int depth, std::vector<FtdcMessage>& messages) {
  const std::size_t first_message = messages.size();
  std::size_t cursor = 0;
  std::size_t count = 0;
  std::uint16_t scalar_fid = 0;
  while (cursor < bytes.size()) {
    if (bytes.size() - cursor < 4) return false;
    const std::uint16_t fid = read_be16(bytes, cursor);
    const std::uint16_t length = read_be16(bytes, cursor + 2);
    cursor += 4;
    if (length > bytes.size() - cursor) return false;
    const View field = bytes.subspan(cursor, length);
    ++count;
    if (fid != 0) scalar_fid = fid;
    const std::uint16_t message_fid = fid == 0 ? scalar_fid : fid;
    FtdcMessage message;
    message.data_count = 1;
    message.content_length = static_cast<std::uint16_t>(length + kFtdcTidBytes);
    message.tid = (static_cast<std::uint32_t>(message_fid) << 16) | length;
    message.decoded.assign(field.begin(), field.end());
    messages.push_back(std::move(message));
    if (fid != kDepthMarketDataFid && fid != kInputOrderFid && length >= 4 && depth < 8) {
      const std::size_t saved = messages.size();
      if (!walk_tts_fields(field, depth + 1, messages)) messages.resize(saved);
    }
    cursor += length;
  }
  if (count != 0) append_scalar_depth(messages, first_message);
  return count != 0;
}

}  // namespace

std::uint16_t read_be16(View bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8) |
                                    bytes[offset + 1]);
}

std::uint32_t read_be24(View bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(bytes[offset]) << 16) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) | bytes[offset + 2];
}

std::uint32_t read_be32(View bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(bytes[offset]) << 24) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

double read_be_double(View bytes, std::size_t offset) {
  std::uint64_t bits = 0;
  for (std::size_t i = 0; i < 8; ++i) bits = (bits << 8) | bytes[offset + i];
  return std::bit_cast<double>(bits);
}

View FtdcMessage::payload() const {
  return View(decoded).subspan(payload_offset, decoded.size() - payload_offset);
}

bool decode_null_run(View input, Bytes& output, std::size_t clear_prefix,
                     std::size_t max_output) {
  output.clear();
  const std::size_t prefix = clear_prefix < input.size() ? clear_prefix : input.size();
  if (prefix > max_output) return false;
  output.insert(output.end(), input.begin(), input.begin() + static_cast<std::ptrdiff_t>(prefix));
  std::size_t cursor = prefix;
  while (cursor < input.size()) {
    const std::uint8_t value = input[cursor++];
    if ((value & 0xf0U) != 0xe0U) {
      if (output.size() == max_output) return false;
      output.push_back(value);
      continue;
    }
    const std::size_t zeros = value & 0x0fU;
    if (zeros == 0) {
      if (cursor == input.size()) return false;
      const std::uint8_t escaped = input[cursor++];
      if ((escaped & 0xf0U) != 0xe0U || output.size() == max_output) return false;
      output.push_back(escaped);
    } else {
      if (zeros > max_output - output.size()) return false;
      output.insert(output.end(), zeros, 0);
    }
  }
  return true;
}

std::optional<std::size_t> ftd_frame_bytes(View input) {
  if (input.size() < kFtdHeaderBytes || input[0] > 2) return std::nullopt;
  const std::size_t extension = input[1];
  const std::size_t body = read_be16(input, 2);
  const std::size_t total = kFtdHeaderBytes + extension + body;
  if (total > kFtdHeaderBytes + 127 + kMaxDecodedBody) return std::nullopt;
  return total;
}

std::optional<FtdFrame> parse_ftd_frame(View input) {
  const auto total = ftd_frame_bytes(input);
  if (!total || input.size() != *total) return std::nullopt;
  const std::size_t body_offset = kFtdHeaderBytes + input[1];
  FtdFrame result;
  result.type = input[0];
  result.extension_length = input[1];
  result.body_length = read_be16(input, 2);
  result.extension = input.subspan(kFtdHeaderBytes, result.extension_length);
  result.body = input.subspan(body_offset, result.body_length);
  return result;
}

std::optional<FtdcMessage> parse_ftdc(const FtdFrame& frame, Encoding encoding) {
  FtdcMessage result;
  if (encoding == Encoding::Plain) {
    if (frame.body.size() > kMaxDecodedBody) return std::nullopt;
    result.decoded.assign(frame.body.begin(), frame.body.end());
  } else if (!decode_null_run(frame.body, result.decoded)) {
    return std::nullopt;
  }
  const View body(result.decoded);
  if (body.size() < kFtdcHeaderBytes) return std::nullopt;
  result.version = body[0];
  result.type = body[1];
  result.unencoded_length = body[2];
  result.chain = body[3];
  result.sequence_series = read_be16(body, 4);
  result.sequence = read_be32(body, 6);
  result.current_sequence = read_be32(body, 10);
  result.data_count = read_be16(body, 14);
  result.content_length = read_be16(body, 16);
  result.request_id = read_be32(body, 18);
  if (result.version != 1 || (result.chain != 'C' && result.chain != 'L')) {
    return std::nullopt;
  }
  if (result.content_length == 0) {
    if (body.size() != kFtdcHeaderBytes) return std::nullopt;
    result.payload_offset = body.size();
    return result;
  }
  if (result.content_length < kFtdcTidBytes ||
      body.size() != kFtdcHeaderBytes + result.content_length)
    return std::nullopt;
  result.tid = read_be32(body, 22);
  result.payload_offset = 26;
  if (result.data_count != 1) return std::nullopt;
  return result;
}

TtsFrame parse_tts(const FtdFrame& frame, Encoding encoding) {
  TtsFrame result;
  result.recognized = walk_tts_fields(frame.body, 0, result.messages);
  if (result.recognized) return result;
  result.messages.clear();
  if (encoding != Encoding::NullRun && frame.type != 2) return result;
  Bytes decoded;
  if (!decode_null_run(frame.body, decoded, 0)) return result;
  result.recognized = walk_tts_fields(decoded, 0, result.messages);
  result.decompressed = result.recognized;
  if (!result.recognized) result.messages.clear();
  return result;
}

std::optional<DepthMarketData> locate_depth_market_data(
    View payload, std::uint16_t declared_struct_bytes) {
  const std::size_t length = declared_struct_bytes;
  constexpr std::size_t fixed = kDepthInstrument + kDepthFixedBytesAfterInstrumentPair;
  if (payload.size() != length || length < fixed || ((length - fixed) & 1U) != 0)
    return std::nullopt;
  const std::size_t instrument_bytes = (length - fixed) / 2;
  if (instrument_bytes != 31 && instrument_bytes != 81) return std::nullopt;
  if (!in_bounds(payload, kDepthAskVolume, 4) ||
      !in_bounds(payload, kDepthInstrument, instrument_bytes))
    return std::nullopt;
  auto instrument = fixed_string(payload, kDepthInstrument, instrument_bytes, true);
  if (!instrument) return std::nullopt;
  for (const char value : *instrument) {
    if (!((value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
          (value >= 'a' && value <= 'z') || value == '.' || value == '_' || value == '-'))
      return std::nullopt;
  }
  DepthMarketData result;
  result.instrument = std::move(*instrument);
  result.last_price = read_be_double(payload, kDepthLastPrice);
  result.volume = static_cast<std::int32_t>(read_be32(payload, kDepthVolume));
  result.bid_price = read_be_double(payload, kDepthBidPrice);
  result.bid_volume = static_cast<std::int32_t>(read_be32(payload, kDepthBidVolume));
  result.ask_price = read_be_double(payload, kDepthAskPrice);
  result.ask_volume = static_cast<std::int32_t>(read_be32(payload, kDepthAskVolume));
  result.declared_struct_bytes = declared_struct_bytes;
  return result;
}

std::optional<DepthMarketData> parse_depth_market_data(const FtdcMessage& message) {
  if (message.fid() != kDepthMarketDataFid || message.content_length == 0)
    return std::nullopt;
  return locate_depth_market_data(message.payload(), message.declared_struct_bytes());
}

std::optional<InputOrder> parse_input_order(const FtdcMessage& message) {
  if (message.content_length == 0) return std::nullopt;
  if (message.fid() == kOrderRefFid) {
    const auto payload = message.payload();
    if (payload.empty() || payload.size() >= kInputOrderRefBytes) return std::nullopt;
    auto order_ref = fixed_string(payload, 0, payload.size(), true);
    if (!order_ref || !std::all_of(order_ref->begin(), order_ref->end(), [](const char value) {
          return value >= '0' && value <= '9';
        }))
      return std::nullopt;
    return InputOrder{std::move(*order_ref), message.request_id,
                      message.declared_struct_bytes()};
  }
  if (message.fid() != kInputOrderFid ||
      message.payload().size() != message.declared_struct_bytes())
    return std::nullopt;
  auto order_ref = fixed_string(message.payload(), kInputOrderRef, kInputOrderRefBytes, true);
  if (!order_ref) return std::nullopt;
  return InputOrder{std::move(*order_ref), message.request_id,
                    message.declared_struct_bytes()};
}

}  // namespace ctpwire
