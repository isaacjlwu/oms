#pragma once

#ifndef PACKET_ABI_BPF
#include <linux/types.h>
#endif

#define PACKET_PAYLOAD_CAP 1400
#define PACKET_RING_BYTES (8 * 1024 * 1024)

enum packet_direction {
  PACKET_DIRECTION_MD_RX = 1,
  PACKET_DIRECTION_TD_TX = 2,
};

struct capture_filter {
  __u8 enabled;
  __u8 family;  /* 4 or 6 */
  __u8 protocol;
  __u8 reserved;
  __u16 local_port;   /* Host byte order; zero is a wildcard. */
  __u16 remote_port;  /* Host byte order; required when enabled. */
  __u32 reserved0;
  __u8 local_addr[16];  /* Network-order bytes; all zero is a wildcard. */
  __u8 remote_addr[16];
};

struct capture_config {
  struct capture_filter md;
  struct capture_filter td;
};

struct kernel_send_event {
  __u64 mono_ns;
  __u32 pid;
  __u32 bytes;
  __u16 src_port;  /* Host byte order. */
  __u16 dst_port;  /* Host byte order. */
  __u8 family;
  __u8 reserved[5];
  __u8 src_addr[16];
  __u8 dst_addr[16];
};

struct packet_event {
  __u64 mono_ns;
  __u32 seq;  /* Host byte order. */
  __u32 wire_payload_len;
  __u32 payload_len;
  __u32 reserved;
  __u16 src_port;  /* Host byte order. */
  __u16 dst_port;  /* Host byte order. */
  __u8 direction;
  __u8 family;
  __u8 tcp_flags;
  __u8 reserved0[5];
  __u8 src_addr[16];
  __u8 dst_addr[16];
  __u8 payload[PACKET_PAYLOAD_CAP];
};

struct capture_dropped {
  __u64 ring_reserve_failed;
  __u64 read_failed;
  __u64 nonlinear_truncated;
  // #region debug-point C:skb-read
  __u64 reader_rejected;
  __u64 payload_unavailable;
  __u64 read_bounds_failed;
  __u64 read_probe_failed;
  __u64 last_offset;
  __u64 last_bytes;
  __u64 last_linear_bytes;
  __u64 last_data_offset;
  __u64 last_network_header;
  __u64 last_tail;
  __u64 last_helper_errno;
  __u64 pull_attempted;
  __u64 pull_failed;
  __u64 last_pull_errno;
  // #endregion
};
