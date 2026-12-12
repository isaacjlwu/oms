#include "vmlinux.h"

#include <bpf/bpf_core_read.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "packet_abi.h"

#define IPPROTO_TCP_WIRE 6
#define ETH_P_IP_WIRE 0x0800
#define ETH_P_IPV6_WIRE 0x86DD
#define ETH_P_8021Q_WIRE 0x8100
#define ETH_P_8021AD_WIRE 0x88A8

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(max_entries, 1);
  __type(key, __u32);
  __type(value, struct capture_config);
} config_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(max_entries, 1);
  __type(key, __u32);
  __type(value, struct capture_dropped);
} dropped_map SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
  __uint(max_entries, 1);
  __type(key, __u32);
  __type(value, struct packet_event);
} event_staging SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
  __uint(max_entries, 1);
  __type(key, __u32);
  __type(value, struct kernel_send_event);
} kernel_send_staging SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_RINGBUF);
  __uint(max_entries, PACKET_RING_BYTES);
} events SEC(".maps");

struct skb_reader {
  struct __sk_buff *skb;
  __u32 packet_bytes;
  __u32 network_offset;
};

static __always_inline struct capture_dropped *dropped_value(void) {
  const __u32 key = 0;
  return bpf_map_lookup_elem(&dropped_map, &key);
}

static __always_inline void count_ring_drop(void) {
  struct capture_dropped *value = dropped_value();
  if (value) __sync_fetch_and_add(&value->ring_reserve_failed, 1);
}

static __always_inline void count_read_failure(void) {
  struct capture_dropped *value = dropped_value();
  if (value) __sync_fetch_and_add(&value->read_failed, 1);
}

/* Read from the MAC-derived absolute offset; the TC helper handles both
 * linear and non-linear skb storage. */
static __always_inline int read_skb_packet(const struct skb_reader *reader,
                                           __u32 offset, void *destination,
                                           __u32 bytes) {
  if (offset > reader->packet_bytes || bytes > reader->packet_bytes - offset) {
    // #region debug-point C:read-bounds
    struct capture_dropped *debug = dropped_value();
    if (debug) {
      __sync_fetch_and_add(&debug->read_bounds_failed, 1);
      debug->last_offset = offset;
      debug->last_bytes = bytes;
      debug->last_linear_bytes = reader->packet_bytes;
    }
    // #endregion
    count_read_failure();
    return -1;
  }
  const long helper_error = bpf_skb_load_bytes(
      reader->skb, reader->network_offset + offset, destination, bytes);
  if (helper_error < 0) {
    // #region debug-point C:read-probe
    struct capture_dropped *debug = dropped_value();
    if (debug) {
      __sync_fetch_and_add(&debug->read_probe_failed, 1);
      debug->last_helper_errno = (__u64)-helper_error;
      debug->last_offset = offset;
      debug->last_bytes = bytes;
      debug->last_linear_bytes = reader->packet_bytes;
    }
    // #endregion
    count_read_failure();
    return -1;
  }
  return 0;
}

static __always_inline int address_is_zero(const __u8 *address, __u8 family) {
  const int bytes = family == 4 ? 4 : 16;
#pragma unroll
  for (int i = 0; i < 16; ++i) {
    if (i < bytes && address[i] != 0) return 0;
  }
  return 1;
}

static __always_inline int address_equal(const __u8 *left, const __u8 *right,
                                         __u8 family) {
  const int bytes = family == 4 ? 4 : 16;
#pragma unroll
  for (int i = 0; i < 16; ++i) {
    if (i < bytes && left[i] != right[i]) return 0;
  }
  return 1;
}

static __always_inline int filter_match(const struct capture_filter *filter,
                                        __u8 family, const __u8 *source,
                                        const __u8 *destination, __u16 sport,
                                        __u16 dport, __u8 direction) {
  if (!filter->enabled || filter->family != family ||
      filter->protocol != IPPROTO_TCP_WIRE)
    return 0;
  if (direction == PACKET_DIRECTION_MD_RX) {
    if (sport != filter->remote_port) return 0;
    if (filter->local_port != 0 && dport != filter->local_port) return 0;
    if (!address_is_zero(filter->remote_addr, family) &&
        !address_equal(source, filter->remote_addr, family))
      return 0;
    if (!address_is_zero(filter->local_addr, family) &&
        !address_equal(destination, filter->local_addr, family))
      return 0;
  } else {
    if (dport != filter->remote_port) return 0;
    if (filter->local_port != 0 && sport != filter->local_port) return 0;
    if (!address_is_zero(filter->remote_addr, family) &&
        !address_equal(destination, filter->remote_addr, family))
      return 0;
    if (!address_is_zero(filter->local_addr, family) &&
        !address_equal(source, filter->local_addr, family))
      return 0;
  }
  return 1;
}

SEC("kprobe/tcp_sendmsg")
int BPF_KPROBE(on_tcp_sendmsg, struct sock *sk, struct msghdr *msg, size_t size) {
  (void)msg;
  if (size == 0 || size > 0xffffffffULL) return 0;
  const __u32 key = 0;
  struct capture_config *config = bpf_map_lookup_elem(&config_map, &key);
  if (!config) return 0;

  struct kernel_send_event *event = bpf_map_lookup_elem(&kernel_send_staging, &key);
  if (!event) return 0;
#pragma unroll
  for (int i = 0; i < 16; ++i) {
    event->src_addr[i] = 0;
    event->dst_addr[i] = 0;
  }
  const __u16 family = BPF_CORE_READ(sk, __sk_common.skc_family);
  if (family == 2) {
    const __u32 source = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
    const __u32 destination = BPF_CORE_READ(sk, __sk_common.skc_daddr);
    __builtin_memcpy(event->src_addr, &source, sizeof(source));
    __builtin_memcpy(event->dst_addr, &destination, sizeof(destination));
    event->family = 4;
  } else if (family == 10) {
    BPF_CORE_READ_INTO(event->src_addr, sk, __sk_common.skc_v6_rcv_saddr);
    BPF_CORE_READ_INTO(event->dst_addr, sk, __sk_common.skc_v6_daddr);
    event->family = 6;
  } else {
    return 0;
  }
  event->src_port = BPF_CORE_READ(sk, __sk_common.skc_num);
  event->dst_port = bpf_ntohs(BPF_CORE_READ(sk, __sk_common.skc_dport));
  if (!filter_match(&config->td, event->family, event->src_addr, event->dst_addr,
                    event->src_port, event->dst_port, PACKET_DIRECTION_TD_TX))
    return 0;
  event->mono_ns = bpf_ktime_get_ns();
  event->pid = bpf_get_current_pid_tgid() >> 32;
  event->bytes = (__u32)size;
#pragma unroll
  for (int i = 0; i < 5; ++i) event->reserved[i] = 0;
  if (bpf_ringbuf_output(&events, event, sizeof(*event), 0) < 0) count_ring_drop();
  return 0;
}

static __always_inline int ipv6_tcp_offset(const struct skb_reader *reader, int l3,
                                           __u8 next_header, int *tcp_offset) {
  __u8 current = next_header;
  int offset = l3 + 40;
#pragma unroll
  for (int i = 0; i < 4; ++i) {
    if (current == IPPROTO_TCP_WIRE) {
      *tcp_offset = offset;
      return 0;
    }
    if (current == 44 || current == 50 || current == 51 || current == 60 ||
        current == 59)
      return -1;
    if (current != 0 && current != 43) return -1;
    __u8 extension[2] = {};
    if (read_skb_packet(reader, offset, extension, sizeof(extension)) < 0) return -1;
    const int length = (extension[1] + 1) * 8;
    if (length < 8 || length > 256) return -1;
    offset += length;
    current = extension[0];
  }
  if (current != IPPROTO_TCP_WIRE) return -1;
  *tcp_offset = offset;
  return 0;
}

static __always_inline int capture_skb(struct __sk_buff *skb, __u8 direction) {
  const __u64 mono_ns = bpf_ktime_get_ns();
  const __u16 skb_protocol = skb->protocol;
  if (skb_protocol != bpf_htons(ETH_P_IP_WIRE) &&
      skb_protocol != bpf_htons(ETH_P_IPV6_WIRE))
    return 0;
  const __u16 expected_ether_type =
      skb_protocol == bpf_htons(ETH_P_IP_WIRE) ? ETH_P_IP_WIRE : ETH_P_IPV6_WIRE;
  __u8 ethernet[14] = {};
  if (bpf_skb_load_bytes(skb, 0, ethernet, sizeof(ethernet)) < 0) return 0;
  __u16 ether_type = ((__u16)ethernet[12] << 8) | ethernet[13];
  __u32 network_offset = 14;
#pragma unroll
  for (int i = 0; i < 2; ++i) {
    if (ether_type != ETH_P_8021Q_WIRE && ether_type != ETH_P_8021AD_WIRE) break;
    __u8 tag[4] = {};
    if (bpf_skb_load_bytes(skb, network_offset, tag, sizeof(tag)) < 0) return 0;
    ether_type = ((__u16)tag[2] << 8) | tag[3];
    network_offset += 4;
  }
  if (ether_type != expected_ether_type) network_offset = 0;
  if (skb->len <= network_offset) return 0;
  struct skb_reader reader = {skb, skb->len - network_offset, network_offset};
  const int l3 = 0;

  __u8 family = 0;
  __u8 source[16] = {};
  __u8 destination[16] = {};
  int tcp_offset = 0;
  __u32 ip_payload_len = 0;

  if (skb_protocol == bpf_htons(ETH_P_IP_WIRE)) {
    __u8 ip[20] = {};
    if (read_skb_packet(&reader, l3, ip, sizeof(ip)) < 0) return 0;
    const int ihl = (ip[0] & 0x0f) * 4;
    const __u32 total_length = ((__u32)ip[2] << 8) | ip[3];
    const __u16 fragment = ((__u16)ip[6] << 8) | ip[7];
    if ((ip[0] >> 4) != 4 || ihl < 20 || ihl > 60 ||
        total_length < (__u32)ihl + 20 || ip[9] != IPPROTO_TCP_WIRE ||
        (fragment & 0x3fff) != 0)
      return 0;
    family = 4;
    __builtin_memcpy(source, ip + 12, 4);
    __builtin_memcpy(destination, ip + 16, 4);
    tcp_offset = l3 + ihl;
    ip_payload_len = total_length - ihl;
  } else if (skb_protocol == bpf_htons(ETH_P_IPV6_WIRE)) {
    __u8 ip[40] = {};
    if (read_skb_packet(&reader, l3, ip, sizeof(ip)) < 0) return 0;
    if ((ip[0] >> 4) != 6) return 0;
    family = 6;
    __builtin_memcpy(source, ip + 8, 16);
    __builtin_memcpy(destination, ip + 24, 16);
    ip_payload_len = ((__u32)ip[4] << 8) | ip[5];
    if (ip_payload_len < 20) return 0;
    if (ipv6_tcp_offset(&reader, l3, ip[6], &tcp_offset) < 0) return 0;
    const __u32 extension_bytes = tcp_offset - (l3 + 40);
    if (extension_bytes > ip_payload_len) return 0;
    ip_payload_len -= extension_bytes;
  } else {
    return 0;
  }

  __u8 tcp[20] = {};
  if (read_skb_packet(&reader, tcp_offset, tcp, sizeof(tcp)) < 0) return 0;
  const int tcp_length = (tcp[12] >> 4) * 4;
  if (tcp_length < 20 || tcp_length > 60 || ip_payload_len < (__u32)tcp_length)
    return 0;
  const __u16 sport = ((__u16)tcp[0] << 8) | tcp[1];
  const __u16 dport = ((__u16)tcp[2] << 8) | tcp[3];

  const __u32 key = 0;
  struct capture_config *config = bpf_map_lookup_elem(&config_map, &key);
  if (!config) return 0;
  const struct capture_filter *filter =
      direction == PACKET_DIRECTION_MD_RX ? &config->md : &config->td;
  if (!filter_match(filter, family, source, destination, sport, dport, direction))
    return 0;

  const __u32 wire_payload_len = ip_payload_len - tcp_length;
  if (wire_payload_len == 0) return 0;
  const __u32 payload_offset = tcp_offset + tcp_length;
  if (payload_offset >= reader.packet_bytes) {
    // #region debug-point C:payload-unavailable
    struct capture_dropped *debug = dropped_value();
    if (debug) {
      __sync_fetch_and_add(&debug->payload_unavailable, 1);
      debug->last_offset = payload_offset;
      debug->last_bytes = wire_payload_len;
      debug->last_linear_bytes = reader.packet_bytes;
    }
    // #endregion
    count_read_failure();
    return 0;
  }
  __u32 payload_len = wire_payload_len > PACKET_PAYLOAD_CAP ? PACKET_PAYLOAD_CAP
                                                             : wire_payload_len;
  /* The length is already at most 1400; the barrier and mask preserve an
   * explicit non-negative range in the generated BPF instructions. */
  barrier_var(payload_len);
  payload_len &= 0x7ff;
  if (payload_len > PACKET_PAYLOAD_CAP || payload_len == 0) return 0;

  struct packet_event *event = bpf_map_lookup_elem(&event_staging, &key);
  if (!event) return 0;
  event->mono_ns = mono_ns;
  event->seq = ((__u32)tcp[4] << 24) | ((__u32)tcp[5] << 16) |
               ((__u32)tcp[6] << 8) | tcp[7];
  event->wire_payload_len = wire_payload_len;
  event->payload_len = payload_len;
  event->reserved = 0;
  event->src_port = sport;
  event->dst_port = dport;
  event->direction = direction;
  event->family = family;
  event->tcp_flags = tcp[13];
#pragma unroll
  for (int i = 0; i < 5; ++i) event->reserved0[i] = 0;
  __builtin_memcpy(event->src_addr, source, 16);
  __builtin_memcpy(event->dst_addr, destination, 16);
  // #region debug-point C:payload-linearization
  const long pull_error = bpf_skb_pull_data(reader.skb, 0);
  struct capture_dropped *pull_debug = dropped_value();
  if (pull_debug) {
    __sync_fetch_and_add(&pull_debug->pull_attempted, 1);
    if (pull_error < 0) {
      __sync_fetch_and_add(&pull_debug->pull_failed, 1);
      pull_debug->last_pull_errno = (__u64)-pull_error;
    }
  }
  // #endregion
  if (read_skb_packet(&reader, payload_offset, event->payload, payload_len) < 0)
    return 0;
  if (bpf_ringbuf_output(&events, event, sizeof(*event), 0) < 0)
    count_ring_drop();
  return 0;
}

SEC("tc")
int on_tc_ingress(struct __sk_buff *ctx) {
  return capture_skb(ctx, PACKET_DIRECTION_MD_RX);
}

SEC("tc")
int on_tc_egress(struct __sk_buff *ctx) {
  return capture_skb(ctx, PACKET_DIRECTION_TD_TX);
}

char LICENSE[] SEC("license") = "GPL";
