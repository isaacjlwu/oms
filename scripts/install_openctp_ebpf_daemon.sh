#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${EBPF_BUILD_DIR:-/tmp/ebpf-live-build}"
CONFIG="${1:-$ROOT/config/openctp_sim.ini}"
CPU="${OPENCTP_COLLECTOR_CPU:-0}"
LOG_GROUP="${OPENCTP_LOG_GROUP:-${SUDO_USER:-$(id -un)}}"
TD_FRONT="${OPENCTP_TD_FRONT:-tcp://trading.openctp.cn:30001}"
MD_FRONT="${OPENCTP_MD_FRONT:-tcp://trading.openctp.cn:30011}"

if (( EUID != 0 )); then
  echo "run with sudo: sudo $0 [config.ini]" >&2
  exit 1
fi
for path in "$CONFIG" "$BUILD_DIR/latency_collector" "$BUILD_DIR/packet_capture.bpf.o"; do
  [[ -r "$path" ]] || { echo "required file is missing: $path" >&2; exit 1; }
done
taskset -c "$CPU" true >/dev/null 2>&1 || { echo "invalid collector CPU: $CPU" >&2; exit 2; }
getent group "$LOG_GROUP" >/dev/null || { echo "log group does not exist: $LOG_GROUP" >&2; exit 1; }

install -d -m 0755 /opt/quant-openctp/scripts
install -m 0755 "$ROOT/scripts/openctp_ebpf_daemon.py" /opt/quant-openctp/scripts/openctp_ebpf_daemon.py
install -m 0755 "$ROOT/scripts/start_openctp_ebpf.sh" /opt/quant-openctp/scripts/start_openctp_ebpf.sh
install -m 0755 "$ROOT/scripts/openctp_env_select.py" /opt/quant-openctp/scripts/openctp_env_select.py
install -m 0755 "$BUILD_DIR/latency_collector" /opt/quant-openctp/latency_collector
install -m 0644 "$BUILD_DIR/packet_capture.bpf.o" /opt/quant-openctp/packet_capture.bpf.o

install -d -m 0755 /etc/quant-openctp
install -m 0600 "$CONFIG" /etc/quant-openctp/openctp_sim.ini
cat > /etc/quant-openctp/ebpf-daemon.env <<EOF
OPENCTP_AUTOSELECT=0
OPENCTP_CAPTURE_ANY_FRONT=1
OPENCTP_COLLECTOR_CPU=$CPU
OPENCTP_MD_FRONT=$MD_FRONT
OPENCTP_TD_FRONT=$TD_FRONT
EOF
chmod 0600 /etc/quant-openctp/ebpf-daemon.env
install -d -o root -g "$LOG_GROUP" -m 2750 /var/log/quant-openctp
install -m 0644 "$ROOT/scripts/quant-openctp-ebpf.service" /etc/systemd/system/quant-openctp-ebpf.service

systemctl daemon-reload
systemctl enable quant-openctp-ebpf.service
systemctl restart quant-openctp-ebpf.service
systemctl --no-pager --full status quant-openctp-ebpf.service
