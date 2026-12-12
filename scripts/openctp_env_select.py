#!/usr/bin/env python3

import argparse
import configparser
import html
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time
from urllib.request import Request, urlopen

MONITOR_URL = "http://openctp.cn/simenv.html"
FRONT_PATTERN = re.compile(r"tcp://[A-Za-z0-9._-]+:[0-9]{1,5}")
LATENCY_PATTERN = re.compile(r"response time:\s*([0-9]+)\s*milliseconds?", re.IGNORECASE)


def cell_text(value):
    value = re.sub(r"<[^>]*>", "", value)
    return " ".join(html.unescape(value).split())


def parse_monitor(document):
    records = []
    environment = ""
    for row in re.findall(r"<tr\b[^>]*>(.*?)</tr>", document, re.IGNORECASE | re.DOTALL):
        cells = [cell_text(cell) for cell in
                 re.findall(r"<t[dh]\b[^>]*>(.*?)</t[dh]>", row, re.IGNORECASE | re.DOTALL)]
        if len(cells) == 4:
            environment, service, status, details = cells
        elif len(cells) == 3 and environment:
            service, status, details = cells
        else:
            continue
        front = FRONT_PATTERN.search(details)
        latency = LATENCY_PATTERN.search(details)
        if front and latency:
            records.append({
                "environment": environment,
                "service": service,
                "status": status,
                "front": front.group(0),
                "latency_ms": int(latency.group(1)),
            })
    return records


def choose(records, names, service):
    candidates = [
        record for record in records
        if record["environment"] in names
        and record["service"] == service
        and record["status"] == "running"
    ]
    if not candidates:
        raise RuntimeError(f"no running {service} front for: {', '.join(names)}")
    return min(candidates, key=lambda record: (
        record["latency_ms"], names.index(record["environment"]), record["front"]))


def configured_fronts(config_path):
    parser = configparser.ConfigParser()
    with open(config_path, encoding="utf-8") as source:
        parser.read_file(source)
    return parser["md"]["front_address"], parser["trader"]["front_address"]


def cache_path(environment):
    configured = os.environ.get("OPENCTP_SELECTION_CACHE")
    if configured:
        return Path(configured)
    return Path(tempfile.gettempdir()) / f"quant-openctp-{environment}-{os.getuid()}-selection.json"


def read_cache(path, config_path, ttl_seconds):
    if ttl_seconds <= 0 or not path.is_file():
        return None
    try:
        with path.open(encoding="utf-8") as source:
            cached = json.load(source)
        if cached["config"] != str(Path(config_path).resolve()):
            return None
        if time.time() - float(cached["created"]) > ttl_seconds:
            return None
        md = cached["md"]
        td = cached["td"]
        if not FRONT_PATTERN.fullmatch(md["front"]) or not FRONT_PATTERN.fullmatch(td["front"]):
            return None
        return md, td
    except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError):
        return None


def write_cache(path, config_path, md, td):
    temporary = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    payload = {"config": str(Path(config_path).resolve()), "created": time.time(), "md": md, "td": td}
    try:
        with temporary.open("w", encoding="utf-8") as destination:
            json.dump(payload, destination)
        os.chmod(temporary, 0o600)
        os.replace(temporary, path)
    except OSError as error:
        print(f"selection cache warning: {error}", file=sys.stderr)
        try:
            temporary.unlink()
        except OSError:
            pass


def describe(service, selected):
    print(
        f"selected {service}: {selected['environment']} {selected['front']} "
        f"monitor_latency={selected['latency_ms']}ms",
        file=sys.stderr,
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--environment", choices=("7x24", "sim"), required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--refresh", action="store_true")
    args = parser.parse_args()

    configured_md, configured_td = configured_fronts(args.config)
    override_md = os.environ.get("OPENCTP_MD_FRONT")
    override_td = os.environ.get("OPENCTP_TD_FRONT")
    auto_select = os.environ.get("OPENCTP_AUTOSELECT", "1").lower() not in ("0", "false", "no")
    ttl_seconds = int(os.environ.get("OPENCTP_SELECTION_TTL_SECONDS", "300"))
    cache = cache_path(args.environment)

    md = td = None
    if auto_select and not args.refresh and not override_md and not override_td:
        cached = read_cache(cache, args.config, ttl_seconds)
        if cached:
            md, td = cached
            print(f"using cached OpenCTP selection from {cache}", file=sys.stderr)

    if md is None and auto_select:
        try:
            request = Request(MONITOR_URL, headers={"User-Agent": "quant-openctp-env-selector/1.0"})
            with urlopen(request, timeout=8) as response:
                document = response.read().decode("utf-8", errors="replace")
        except OSError as error:
            print(f"monitor fetch failed ({error}); using configured fronts", file=sys.stderr)
        else:
            records = parse_monitor(document)
            md_names = ["openctp-7x24"]
            td_names = ["openctp-7x24"] if args.environment == "7x24" else [
                "openctp-仿真", "openctp-vip仿真"]
            md = choose(records, md_names, "行情前置")
            td = choose(records, td_names, "交易前置")
            describe("MD", md)
            describe("TD", td)
            if not override_md and not override_td:
                write_cache(cache, args.config, md, td)

    if md is None:
        md = {"environment": "configured", "front": configured_md, "latency_ms": -1}
    if td is None:
        td = {"environment": "configured", "front": configured_td, "latency_ms": -1}
    if override_md:
        md = dict(md, front=override_md, environment="override")
    if override_td:
        td = dict(td, front=override_td, environment="override")

    print(md["front"])
    print(td["front"])


if __name__ == "__main__":
    main()
