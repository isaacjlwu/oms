#include "flow_parser.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace ctpwire {
namespace {

bool serial_less(std::uint32_t left, std::uint32_t right) {
  return static_cast<std::int32_t>(left - right) < 0;
}

bool serial_less_equal(std::uint32_t left, std::uint32_t right) {
  return left == right || serial_less(left, right);
}

struct StreamSpan {
  std::uint32_t seq{0};
  std::uint64_t mono_ns{0};
  Bytes bytes;
};

struct PendingSegment {
  std::uint32_t seq{0};
  std::uint64_t mono_ns{0};
  Bytes bytes;
};

struct ReassemblyResult {
  std::vector<StreamSpan> spans;
  bool reset{false};
};

class Reassembler {
 public:
  explicit Reassembler(std::uint64_t timeout_ns) : timeout_ns_(timeout_ns) {}

  ReassemblyResult push(std::uint32_t seq, std::uint64_t mono_ns, View bytes,
                        std::uint32_t wire_bytes, FlowStats& stats) {
    ReassemblyResult result;
    if (bytes.empty()) return result;
    if (wire_bytes != bytes.size()) {
      ++stats.truncated;
      ++stats.reassembly_gap;
      reset();
      result.reset = true;
      return result;
    }
    if (!initialized_) {
      initialized_ = true;
      next_seq_ = seq;
    }
    if (serial_less(seq, next_seq_)) {
      const std::uint32_t end = seq + static_cast<std::uint32_t>(bytes.size());
      if (serial_less_equal(end, next_seq_)) {
        ++stats.overlap;
        return result;
      }
      const std::uint32_t trim = next_seq_ - seq;
      bytes = bytes.subspan(trim);
      seq = next_seq_;
      ++stats.overlap;
    }
    if (serial_less(next_seq_, seq)) {
      if (pending_.empty()) {
        ++stats.reassembly_gap;
        gap_since_ns_ = mono_ns;
      }
      ++stats.out_of_order;
      store_pending(seq, mono_ns, bytes, stats);
      return result;
    }

    append_contiguous(result, seq, mono_ns, bytes);
    drain_pending(result, stats);
    return result;
  }

  bool poll(std::uint64_t mono_ns, FlowStats& stats) {
    if (pending_.empty() || mono_ns < gap_since_ns_ ||
        mono_ns - gap_since_ns_ < timeout_ns_)
      return false;
    ++stats.reassembly_timeout;
    reset();
    return true;
  }

 private:
  void store_pending(std::uint32_t seq, std::uint64_t mono_ns, View bytes,
                     FlowStats& stats) {
    for (const auto& pending : pending_) {
      if (pending.seq == seq && pending.bytes.size() == bytes.size()) {
        ++stats.overlap;
        return;
      }
    }
    if (pending_.size() == 64) {
      ++stats.pending_dropped;
      return;
    }
    pending_.push_back(PendingSegment{seq, mono_ns, Bytes(bytes.begin(), bytes.end())});
  }

  void append_contiguous(ReassemblyResult& result, std::uint32_t seq,
                         std::uint64_t mono_ns, View bytes) {
    result.spans.push_back(StreamSpan{seq, mono_ns, Bytes(bytes.begin(), bytes.end())});
    next_seq_ = seq + static_cast<std::uint32_t>(bytes.size());
  }

  void drain_pending(ReassemblyResult& result, FlowStats& stats) {
    for (;;) {
      auto selected = pending_.end();
      for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        const std::uint32_t end = it->seq + static_cast<std::uint32_t>(it->bytes.size());
        if (serial_less_equal(it->seq, next_seq_) && serial_less(next_seq_, end) &&
            (selected == pending_.end() || serial_less(it->seq, selected->seq)))
          selected = it;
      }
      if (selected == pending_.end()) {
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const auto& value) {
          const std::uint32_t end = value.seq + static_cast<std::uint32_t>(value.bytes.size());
          return serial_less_equal(end, next_seq_);
        }), pending_.end());
        if (pending_.empty()) gap_since_ns_ = 0;
        return;
      }
      PendingSegment value = std::move(*selected);
      pending_.erase(selected);
      const std::uint32_t trim = next_seq_ - value.seq;
      if (trim != 0) ++stats.overlap;
      View bytes(value.bytes);
      bytes = bytes.subspan(trim);
      const std::uint32_t seq = next_seq_;
      append_contiguous(result, seq, value.mono_ns, bytes);
    }
  }

  void reset() {
    initialized_ = false;
    next_seq_ = 0;
    pending_.clear();
    gap_since_ns_ = 0;
  }

  bool initialized_{false};
  std::uint32_t next_seq_{0};
  std::uint64_t gap_since_ns_{0};
  std::uint64_t timeout_ns_;
  std::vector<PendingSegment> pending_;
};

class FrameDecoder {
 public:
  std::vector<NetworkMessage> push(const StreamSpan& span, Encoding encoding,
                                   FlowStats& stats) {
    append(span);
    std::vector<NetworkMessage> output;
    if (!synchronized_) synchronize(stats);
    while (synchronized_) {
      if (buffer_.size() < kFtdHeaderBytes) break;
      const auto total = ftd_frame_bytes(buffer_);
      if (!total) {
        ++stats.parse_errors;
        reset(stats);
        break;
      }
      if (buffer_.size() < *total) break;
      const std::uint32_t frame_seq = base_seq_;
      const std::uint64_t timestamp = timestamp_at(frame_seq);
      auto frame = parse_ftd_frame(View(buffer_).first(*total));
      if (!frame) {
        ++stats.parse_errors;
        reset(stats);
        break;
      }
      if (frame->body_length == 0) {
        consume(*total);
        continue;
      }
      auto tts = parse_tts(*frame, encoding);
      if (tts.recognized) {
        for (auto& message : tts.messages) {
          if (message.content_length != 0)
            output.push_back(NetworkMessage{std::move(message), timestamp, tts.decompressed});
        }
        consume(*total);
        continue;
      }
      auto message = parse_ftdc(*frame, encoding);
      bool fallback = false;
      if (!message && encoding == Encoding::NullRun) {
        message = parse_ftdc(*frame, Encoding::Plain);
        fallback = message.has_value();
        if (fallback) ++stats.compression_fallback;
      }
      if (!message) {
        ++stats.parse_errors;
        consume(*total);
        reset(stats);
        break;
      }
      if (message->content_length != 0) {
        output.push_back(NetworkMessage{std::move(*message), timestamp, fallback});
      }
      consume(*total);
      if (buffer_.empty()) synchronized_ = true;
    }
    return output;
  }

  void reset(FlowStats& stats) {
    buffer_.clear();
    ranges_.clear();
    base_seq_ = 0;
    synchronized_ = false;
    ++stats.resyncs;
  }

 private:
  struct Range {
    std::uint32_t begin;
    std::uint32_t end;
    std::uint64_t mono_ns;
  };

  void append(const StreamSpan& span) {
    if (buffer_.empty()) {
      base_seq_ = span.seq;
    } else if (base_seq_ + static_cast<std::uint32_t>(buffer_.size()) != span.seq) {
      buffer_.clear();
      ranges_.clear();
      synchronized_ = false;
      base_seq_ = span.seq;
    }
    buffer_.insert(buffer_.end(), span.bytes.begin(), span.bytes.end());
    ranges_.push_back(Range{span.seq,
                            span.seq + static_cast<std::uint32_t>(span.bytes.size()),
                            span.mono_ns});
  }

  bool plausible(View bytes) const {
    const auto total = ftd_frame_bytes(bytes);
    if (!total) return false;
    const std::size_t extension = bytes[1];
    const std::size_t body = read_be16(bytes, 2);
    if (body == 0) return true;
    if (body < 4) return false;
    const std::size_t body_offset = kFtdHeaderBytes + extension;
    if (bytes.size() < body_offset + 4) return true;
    if (bytes[body_offset] == 1 &&
        (bytes[body_offset + 3] == 'C' || bytes[body_offset + 3] == 'L') &&
        *total >= body_offset + kFtdcHeaderBytes)
      return true;
    return read_be16(bytes, body_offset + 2) <= body - 4;
  }

  void synchronize(FlowStats&) {
    for (;;) {
      if (buffer_.size() < kFtdHeaderBytes) return;
      if (plausible(buffer_)) {
        synchronized_ = true;
        return;
      }
      consume(1);
    }
  }

  std::uint64_t timestamp_at(std::uint32_t seq) const {
    for (const auto& range : ranges_) {
      if (static_cast<std::uint32_t>(seq - range.begin) < range.end - range.begin)
        return range.mono_ns;
    }
    return 0;
  }

  void consume(std::size_t bytes) {
    if (bytes > buffer_.size()) bytes = buffer_.size();
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(bytes));
    base_seq_ += static_cast<std::uint32_t>(bytes);
    for (auto& range : ranges_) {
      if (serial_less_equal(range.end, base_seq_)) continue;
      if (serial_less(range.begin, base_seq_)) range.begin = base_seq_;
    }
    ranges_.erase(std::remove_if(ranges_.begin(), ranges_.end(), [&](const auto& range) {
      return serial_less_equal(range.end, base_seq_);
    }), ranges_.end());
  }

  Bytes buffer_;
  std::vector<Range> ranges_;
  std::uint32_t base_seq_{0};
  bool synchronized_{false};
};

}  // namespace

struct FlowParser::Impl {
  explicit Impl(std::uint64_t timeout_ns) : reassembler(timeout_ns) {}
  Reassembler reassembler;
  FrameDecoder decoder;
};

FlowParser::FlowParser(Encoding encoding, std::uint64_t gap_timeout_ns)
    : impl_(std::make_unique<Impl>(gap_timeout_ns)), encoding_(encoding) {}

FlowParser::~FlowParser() = default;

std::vector<NetworkMessage> FlowParser::push(std::uint32_t seq, std::uint64_t mono_ns,
                                             View bytes, std::uint32_t wire_bytes) {
  auto assembled = impl_->reassembler.push(seq, mono_ns, bytes, wire_bytes, stats_);
  std::vector<NetworkMessage> output;
  if (assembled.reset) impl_->decoder.reset(stats_);
  for (const auto& span : assembled.spans) {
    auto messages = impl_->decoder.push(span, encoding_, stats_);
    output.insert(output.end(), std::make_move_iterator(messages.begin()),
                  std::make_move_iterator(messages.end()));
  }
  return output;
}

void FlowParser::poll(std::uint64_t mono_ns) {
  if (impl_->reassembler.poll(mono_ns, stats_)) impl_->decoder.reset(stats_);
}

}  // namespace ctpwire
