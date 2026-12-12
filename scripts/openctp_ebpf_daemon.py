#!/usr/bin/env python3
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import threading
import time
from datetime import datetime, timedelta


class HourlyLogWriter:
    def __init__(self, directory: Path, retention_hours: int):
        self.directory = directory
        self.retention = timedelta(hours=retention_hours)
        self.directory.mkdir(parents=True, exist_ok=True)
        self.file = None
        self.hour = None
        self.last_prune = 0.0
        self.prune()

    @staticmethod
    def hour_for(timestamp: float) -> datetime:
        return datetime.fromtimestamp(timestamp).astimezone().replace(
            minute=0, second=0, microsecond=0
        )

    def write(self, text: str, timestamp: float | None = None) -> None:
        now = time.time() if timestamp is None else timestamp
        hour = self.hour_for(now)
        if hour != self.hour:
            if self.file is not None:
                self.file.close()
            path = self.directory / f"t2o-{hour.strftime('%Y%m%d-%H')}.log"
            self.file = path.open("a", encoding="utf-8", buffering=1)
            self.hour = hour
        self.file.write(text)
        if not text.endswith("\n"):
            self.file.write("\n")
        self.file.flush()
        if now - self.last_prune >= 300:
            self.prune(now)

    def prune(self, timestamp: float | None = None) -> None:
        now = time.time() if timestamp is None else timestamp
        cutoff = self.hour_for(now) - self.retention
        self.last_prune = now
        for path in self.directory.glob("t2o-????????-??.log"):
            try:
                naive_hour = datetime.strptime(path.stem.removeprefix("t2o-"), "%Y%m%d-%H")
                hour = naive_hour.replace(tzinfo=self.hour.tzinfo if self.hour else self.hour_for(now).tzinfo)
                if hour < cutoff and path != self.directory / f"t2o-{self.hour_for(now).strftime('%Y%m%d-%H')}.log":
                    path.unlink()
            except (ValueError, OSError):
                continue

    def close(self) -> None:
        if self.file is not None:
            self.file.close()
            self.file = None


class CollectorSupervisor:
    def __init__(self, args):
        self.args = args
        self.cpu = int(os.environ.get("OPENCTP_COLLECTOR_CPU", "0"))
        self.writer = HourlyLogWriter(args.log_dir, args.retention_hours)
        self.stopping = threading.Event()
        self.child = None

    def log(self, event: str, **fields) -> None:
        record = {
            "event": event,
            "time": datetime.now().astimezone().isoformat(),
            **fields,
        }
        self.writer.write(json.dumps(record, ensure_ascii=False))

    def stop(self, signum, _frame) -> None:
        self.stopping.set()
        if self.child is not None and self.child.poll() is None:
            try:
                os.killpg(self.child.pid, signal.SIGINT)
            except ProcessLookupError:
                pass

    def run(self) -> int:
        if self.cpu not in os.sched_getaffinity(0):
            raise RuntimeError(f"collector CPU {self.cpu} is outside the allowed affinity")
        os.sched_setaffinity(0, {self.cpu})
        signal.signal(signal.SIGINT, self.stop)
        signal.signal(signal.SIGTERM, self.stop)
        environment = os.environ.copy()
        environment["OPENCTP_COLLECTOR_CPU"] = str(self.cpu)
        command = [
            str(self.args.script),
            self.args.environment,
            str(self.args.config),
        ]
        restart_delay = 2
        self.log("daemon_started", collector_cpu=self.cpu, retention_hours=self.args.retention_hours)
        while not self.stopping.is_set():
            started = time.monotonic()
            try:
                self.child = subprocess.Popen(
                    command,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    bufsize=1,
                    env=environment,
                    start_new_session=True,
                )
            except Exception as error:
                return_code = -1
                self.log("collector_start_error", error=str(error))
            else:
                self.log("collector_started", pid=self.child.pid)
                assert self.child.stdout is not None
                for line in self.child.stdout:
                    self.writer.write(line)
                return_code = self.child.wait()
            if self.stopping.is_set():
                break
            self.log("collector_exited", returncode=return_code, restart_seconds=restart_delay)
            self.stopping.wait(restart_delay)
            if time.monotonic() - started >= 60:
                restart_delay = 2
            else:
                restart_delay = min(30, restart_delay * 2)
        self.writer.close()
        return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", type=Path, required=True)
    parser.add_argument("--environment", choices=("7x24", "sim"), default="sim")
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--log-dir", type=Path, required=True)
    parser.add_argument("--retention-hours", type=int, default=12)
    args = parser.parse_args()
    if args.retention_hours < 1:
        parser.error("retention-hours must be positive")
    if not args.script.is_file() or not os.access(args.script, os.X_OK):
        parser.error(f"collector script is not executable: {args.script}")
    if not args.config.is_file():
        parser.error(f"config is not readable: {args.config}")
    return CollectorSupervisor(args).run()


if __name__ == "__main__":
    raise SystemExit(main())
