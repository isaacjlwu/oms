#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
ENVIRONMENT="${1:-7x24}"
case "$ENVIRONMENT" in
  7x24) DEFAULT_CONFIG="$ROOT/config/openctp_7x24.ini" ;;
  sim) DEFAULT_CONFIG="$ROOT/config/openctp_sim.ini" ;;
  *)
    echo "usage: $0 [7x24|sim] [config.ini]" >&2
    exit 2
    ;;
esac
if (( $# > 2 )); then
  echo "usage: $0 [7x24|sim] [config.ini]" >&2
  exit 2
fi

CONFIG="${2:-${OPENCTP_CONFIG:-$DEFAULT_CONFIG}}"
EBPF_BUILD_DIR="${EBPF_BUILD_DIR:-/tmp/ebpf-live-build}"
COLLECTOR="${OPENCTP_COLLECTOR:-$EBPF_BUILD_DIR/latency_collector}"
BPF_OBJECT="${OPENCTP_BPF_OBJECT:-$EBPF_BUILD_DIR/packet_capture.bpf.o}"
INTERVAL_MS="${OPENCTP_INTERVAL_MS:-1000}"
[[ -r "$CONFIG" ]] || { echo "config not readable: $CONFIG" >&2; exit 1; }
[[ -x "$COLLECTOR" ]] || { echo "collector missing: $COLLECTOR" >&2; exit 1; }
[[ -r "$BPF_OBJECT" ]] || { echo "BPF object missing: $BPF_OBJECT" >&2; exit 1; }

selection="$(python3 "$ROOT/scripts/openctp_env_select.py" \
  --environment "$ENVIRONMENT" --config "$CONFIG")"
mapfile -t selected_fronts <<<"$selection"
if (( ${#selected_fronts[@]} != 2 )); then
  echo "OpenCTP environment selection failed" >&2
  exit 1
fi
export OPENCTP_MD_FRONT="${selected_fronts[0]}"
export OPENCTP_TD_FRONT="${selected_fronts[1]}"

endpoints="$(python3 - "$CONFIG" <<'PY'
import configparser
import os
import socket
import sys

config = configparser.ConfigParser()
with open(sys.argv[1], encoding="utf-8") as source:
    config.read_file(source)
fronts = (
    os.environ.get("OPENCTP_MD_FRONT") or config["md"]["front_address"],
    os.environ.get("OPENCTP_TD_FRONT") or config["trader"]["front_address"],
)
for front in fronts:
    value = front.removeprefix("tcp://")
    host, port = value.rsplit(":", 1)
    host = host.removeprefix("[").removesuffix("]")
    address = socket.getaddrinfo(host, int(port), socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    print(f"{address}:{port}")
PY
)"
mapfile -t resolved <<<"$endpoints"
if (( ${#resolved[@]} != 2 )); then
  echo "failed to resolve OpenCTP front endpoints" >&2
  exit 1
fi

route_interface() {
  local address="$1" route
  route="$(ip -o route get "$address")" || return 1
  [[ "$route" =~ dev[[:space:]]+([^[:space:]]+) ]] || return 1
  printf '%s\n' "${BASH_REMATCH[1]}"
}

if [[ -n "${OPENCTP_IFNAME:-}" ]]; then
  IFNAME="$OPENCTP_IFNAME"
else
  md_host="${resolved[0]%:*}"; md_host="${md_host#[}"; md_host="${md_host%]}"
  td_host="${resolved[1]%:*}"; td_host="${td_host#[}"; td_host="${td_host%]}"
  md_ifname="$(route_interface "$md_host")" || { echo "cannot determine MD route interface" >&2; exit 1; }
  td_ifname="$(route_interface "$td_host")" || { echo "cannot determine TD route interface" >&2; exit 1; }
  [[ "$md_ifname" == "$td_ifname" ]] || { echo "MD/TD use different interfaces; set OPENCTP_IFNAME explicitly" >&2; exit 1; }
  IFNAME="$md_ifname"
fi

if [[ "${OPENCTP_CAPTURE_ANY_FRONT:-0}" == "1" ]]; then
  md_port="${resolved[0]##*:}"
  td_port="${resolved[1]##*:}"
  resolved=("0.0.0.0:$md_port" "0.0.0.0:$td_port")
fi

if (( EUID == 0 )); then
  privilege=()
else
  privilege=(sudo)
fi

echo "MD front: ${resolved[0]}"
echo "TD front: ${resolved[1]}"
echo "TC interface: $IFNAME"
collector_command=("$COLLECTOR")
if [[ -n "${OPENCTP_COLLECTOR_CPU:-}" ]]; then
  command -v taskset >/dev/null || { echo "taskset is required for CPU affinity" >&2; exit 1; }
  taskset -c "$OPENCTP_COLLECTOR_CPU" true >/dev/null 2>&1 || {
    echo "invalid collector CPU affinity: $OPENCTP_COLLECTOR_CPU" >&2
    exit 2
  }
  collector_command=(taskset -c "$OPENCTP_COLLECTOR_CPU" "$COLLECTOR")
fi

echo "Starting eBPF collector; press Ctrl-C to stop."
exec "${privilege[@]}" "${collector_command[@]}" \
  --object "$BPF_OBJECT" \
  --md-front "${resolved[0]}" \
  --td-front "${resolved[1]}" \
  --ifname "$IFNAME" \
  --interval-ms "$INTERVAL_MS"
