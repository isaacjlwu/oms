#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ctpwire {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

inline constexpr std::size_t kFtdHeaderBytes = 4;
inline constexpr std::size_t kFtdcHeaderBytes = 22;
inline constexpr std::size_t kFtdcTidBytes = 4;
inline constexpr std::uint16_t kDepthMarketDataFid = 0x0012;
inline constexpr std::uint16_t kInputOrderFid = 0x0400;
inline constexpr std::uint16_t kOrderRefFid = 0x0667;
inline constexpr std::size_t kMaxDecodedBody = 1024 * 1024;

enum class Encoding { Plain, NullRun };

struct FtdFrame {
  std::uint8_t type{0};
  std::uint8_t extension_length{0};
  std::uint32_t body_length{0};
  View extension;
  View body;
};

struct FtdcMessage {
  std::uint8_t version{0};
  std::uint8_t type{0};
  std::uint8_t unencoded_length{0};
  std::uint8_t chain{0};
  std::uint16_t sequence_series{0};
  std::uint32_t sequence{0};
  std::uint32_t current_sequence{0};
  std::uint16_t data_count{0};
  std::uint16_t content_length{0};
  std::uint32_t request_id{0};
  std::uint32_t tid{0};
  Bytes decoded;
  std::size_t payload_offset{0};

  std::uint16_t fid() const { return static_cast<std::uint16_t>(tid >> 16); }
  std::uint16_t declared_struct_bytes() const { return static_cast<std::uint16_t>(tid); }
  View payload() const;
};

struct DepthMarketData {
  std::string instrument;
  double last_price{0};
  double bid_price{0};
  double ask_price{0};
  std::int32_t volume{0};
  std::int32_t bid_volume{0};
  std::int32_t ask_volume{0};
  std::uint16_t declared_struct_bytes{0};
};

struct InputOrder {
  std::string order_ref;
  std::uint32_t request_id{0};
  std::uint16_t declared_struct_bytes{0};
};

std::uint16_t read_be16(View bytes, std::size_t offset);
std::uint32_t read_be24(View bytes, std::size_t offset);
std::uint32_t read_be32(View bytes, std::size_t offset);
double read_be_double(View bytes, std::size_t offset);

bool decode_null_run(View input, Bytes& output, std::size_t clear_prefix = 8,
                     std::size_t max_output = kMaxDecodedBody);
std::optional<std::size_t> ftd_frame_bytes(View input);
std::optional<FtdFrame> parse_ftd_frame(View input);
struct TtsFrame {
  bool recognized{false};
  bool decompressed{false};
  std::vector<FtdcMessage> messages;
};

std::optional<FtdcMessage> parse_ftdc(const FtdFrame& frame, Encoding encoding);
TtsFrame parse_tts(const FtdFrame& frame, Encoding encoding);

std::optional<DepthMarketData> locate_depth_market_data(
    View payload, std::uint16_t declared_struct_bytes);
std::optional<DepthMarketData> parse_depth_market_data(const FtdcMessage& message);
std::optional<InputOrder> parse_input_order(const FtdcMessage& message);

}  // namespace ctpwire
