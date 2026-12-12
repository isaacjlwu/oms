#pragma once

#include "ctp_protocol.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ctpwire {

struct NetworkMessage {
  FtdcMessage message;
  std::uint64_t mono_ns{0};
  bool plain_fallback{false};
};

struct FlowStats {
  std::uint64_t reassembly_gap{0};
  std::uint64_t reassembly_timeout{0};
  std::uint64_t out_of_order{0};
  std::uint64_t overlap{0};
  std::uint64_t pending_dropped{0};
  std::uint64_t truncated{0};
  std::uint64_t parse_errors{0};
  std::uint64_t resyncs{0};
  std::uint64_t compression_fallback{0};
};

class FlowParser {
 public:
  explicit FlowParser(Encoding encoding, std::uint64_t gap_timeout_ns = 200'000'000ULL);
  ~FlowParser();

  std::vector<NetworkMessage> push(std::uint32_t seq, std::uint64_t mono_ns,
                                   View bytes, std::uint32_t wire_bytes);
  void poll(std::uint64_t mono_ns);
  const FlowStats& stats() const { return stats_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  Encoding encoding_;
  FlowStats stats_;

  FlowParser(const FlowParser&) = delete;
  FlowParser& operator=(const FlowParser&) = delete;
};

}  // namespace ctpwire
