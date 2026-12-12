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
if (( EUID == 0 )); then
  echo "run the market/strategy/risk/OMS pipeline as a regular user; only the eBPF script needs sudo" >&2
  exit 1
fi

CONFIG="${2:-${OPENCTP_CONFIG:-$DEFAULT_CONFIG}}"
RUN_DIR="${OPENCTP_RUN_DIR:-/tmp/quant-openctp-${ENVIRONMENT}-$(id -u)}"
RAW_JOURNAL_DIR="${OPENCTP_RAW_JOURNAL_DIR:-/dev/shm/quant_openctp_${ENVIRONMENT}_raw_$(id -u)}"
MD_BIN="${OPENCTP_MD_BIN:-$ROOT/../market_data_feed/build/live-openctp/openctp_md}"
STRATEGY_BIN="${OPENCTP_STRATEGY_BIN:-$ROOT/oms/build/live/live_strategy}"
RISK_BIN="${OPENCTP_RISK_BIN:-$ROOT/oms/build/live/live_risk}"
OMS_BIN="${OPENCTP_OMS_BIN:-$ROOT/oms/build/live/live_order_manager}"

[[ -r "$CONFIG" ]] || { echo "config not readable: $CONFIG" >&2; exit 1; }
if [[ -e "$RAW_JOURNAL_DIR" && ! -w "$RAW_JOURNAL_DIR" ]]; then
  echo "raw journal is not writable by $(id -un): $RAW_JOURNAL_DIR" >&2
  exit 1
fi
for binary in "$MD_BIN" "$STRATEGY_BIN" "$RISK_BIN" "$OMS_BIN"; do
  [[ -x "$binary" ]] || { echo "executable missing: $binary" >&2; exit 1; }
done
mkdir -p "$RUN_DIR"
chmod 700 "$RUN_DIR"
RUNTIME_CONFIG="$RUN_DIR/live.ini"
cp "$CONFIG" "$RUNTIME_CONFIG"
chmod 600 "$RUNTIME_CONFIG"

selection="$(python3 "$ROOT/scripts/openctp_env_select.py" \
  --environment "$ENVIRONMENT" --config "$CONFIG")"
mapfile -t selected_fronts <<<"$selection"
if (( ${#selected_fronts[@]} != 2 )); then
  echo "OpenCTP environment selection failed" >&2
  exit 1
fi

python3 - "$RUNTIME_CONFIG" "${selected_fronts[0]}" "${selected_fronts[1]}" "$RAW_JOURNAL_DIR" <<'PY'
import configparser
import sys

path, md_front, td_front, raw_journal_dir = sys.argv[1:]
config = configparser.ConfigParser()
with open(path, encoding="utf-8") as source:
    config.read_file(source)
config["md"]["front_address"] = md_front
config["md"]["raw_journal_dir"] = raw_journal_dir
config["trader"]["front_address"] = td_front
with open(path, "w", encoding="utf-8") as destination:
    config.write(destination)
PY
chmod 600 "$RUNTIME_CONFIG"

process_cpus=()
if [[ -n "${OPENCTP_CPU_LIST:-}" ]]; then
  IFS=',' read -r -a process_cpus <<<"$OPENCTP_CPU_LIST"
  if (( ${#process_cpus[@]} != 4 )); then
    echo "OPENCTP_CPU_LIST must contain md,strategy,risk,oms CPUs" >&2
    exit 2
  fi
  command -v taskset >/dev/null || { echo "taskset is required for CPU affinity" >&2; exit 1; }
  for cpu in "${process_cpus[@]}"; do
    taskset -c "$cpu" true >/dev/null 2>&1 || { echo "invalid CPU affinity: $cpu" >&2; exit 2; }
  done
fi

pids=()
cleanup() {
  trap - EXIT INT TERM
  for pid in "${pids[@]}"; do
    kill "$pid" 2>/dev/null || true
  done
  for pid in "${pids[@]}"; do
    wait "$pid" 2>/dev/null || true
  done
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

start_process() {
  local name="$1"
  shift
  local -a affinity=()
  if (( ${#process_cpus[@]} != 0 )); then
    affinity=(taskset -c "${process_cpus[${#pids[@]}]}")
  fi
  "${affinity[@]}" "$@" >"$RUN_DIR/$name.log" 2>&1 &
  pids+=("$!")
  echo "started $name pid=${pids[-1]} cpu=${process_cpus[${#pids[@]}-1]:-unpinned} log=$RUN_DIR/$name.log"
}

start_process md "$MD_BIN" "$RUNTIME_CONFIG"
start_process strategy "$STRATEGY_BIN" "$RUNTIME_CONFIG"
start_process risk "$RISK_BIN" "$RUNTIME_CONFIG"
start_process oms "$OMS_BIN" "$RUNTIME_CONFIG"

echo "OpenCTP $ENVIRONMENT pipeline is running; press Ctrl-C to stop all four processes."
set +e
wait -n "${pids[@]}"
status=$?
set -e
if (( status == 0 )); then
  echo "one process exited; stopping the remaining processes."
else
  echo "one process failed with status $status; stopping the remaining processes." >&2
fi
exit "$status"
