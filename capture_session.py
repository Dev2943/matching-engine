#!/usr/bin/env python3
"""
capture_session.py — record a real engine session for the deployed dashboard.

Run this on the machine the engine actually performs on, with the bridge
already running. It writes engine_session.json, which the Streamlit tab replays
when no live engine is reachable.

    node web/bridge.js          # terminal 1, RATE=4 recommended
    python3 capture_session.py  # terminal 2

Why record rather than deploy the engine: the measurements only mean anything on
dedicated cores. On a shared, throttled cloud vCPU the same binary reports tens
of microseconds, and a viewer would reasonably conclude the engine is slow. A
recording from real hardware, labelled as a recording, is both cheaper and more
truthful than a live feed from hardware that can't do the thing being measured.
"""

import argparse
import json
import platform
import subprocess
import sys
import time
import urllib.request
from datetime import datetime, timezone

DEFAULT_URL = "http://localhost:8080/stream"


def mac_model() -> str:
    """Best-effort hardware name, so the recording says where it came from."""
    try:
        if sys.platform == "darwin":
            out = subprocess.check_output(
                ["sysctl", "-n", "machdep.cpu.brand_string"],
                stderr=subprocess.DEVNULL, timeout=3,
            )
            return out.decode().strip()
    except Exception:
        pass
    return platform.processor() or platform.machine() or "unknown"


def core_counts():
    try:
        if sys.platform == "darwin":
            p = int(subprocess.check_output(
                ["sysctl", "-n", "hw.perflevel0.logicalcpu"],
                stderr=subprocess.DEVNULL, timeout=3).decode().strip())
            e = int(subprocess.check_output(
                ["sysctl", "-n", "hw.perflevel1.logicalcpu"],
                stderr=subprocess.DEVNULL, timeout=3).decode().strip())
            return p, e
    except Exception:
        pass
    return None, None


def capture(url: str, seconds: float, max_frames: int):
    frames = []
    started = time.time()
    req = urllib.request.Request(url, headers={"Accept": "text/event-stream"})

    print(f"Recording from {url} for {seconds:.0f}s ...")
    with urllib.request.urlopen(req, timeout=10) as resp:
        while time.time() - started < seconds and len(frames) < max_frames:
            line = resp.readline()
            if not line:
                break
            if not line.startswith(b"data: "):
                continue
            try:
                frame = json.loads(line[6:].decode("utf-8"))
            except json.JSONDecodeError:
                continue
            # Skip warm-up: the first windows carry no histogram, and the ring
            # genuinely does back up while the book faults in its level arrays.
            if not frame.get("tick_to_book", {}).get("n"):
                continue
            frames.append(frame)
            if len(frames) % 25 == 0:
                el = time.time() - started
                print(f"  {len(frames)} frames  ({el:.0f}s)", end="\r", flush=True)
    print()
    return frames


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--seconds", type=float, default=30.0)
    ap.add_argument("--max-frames", type=int, default=400)
    ap.add_argument("--out", default="engine_session.json")
    args = ap.parse_args()

    try:
        frames = capture(args.url, args.seconds, args.max_frames)
    except Exception as exc:
        print(f"Could not read {args.url}: {exc}")
        print("Is the bridge running?  node web/bridge.js")
        sys.exit(1)

    if len(frames) < 10:
        print(f"Only {len(frames)} usable frames. Let the engine warm up and retry.")
        sys.exit(1)

    p50s = sorted(f["tick_to_book"]["p50"] for f in frames)
    svc = sorted(f["service"]["p50"] for f in frames)
    mps = sorted(f["mps"] for f in frames)
    mid = len(frames) // 2

    pcores, ecores = core_counts()
    doc = {
        "captured_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "hardware": mac_model(),
        "performance_cores": pcores,
        "efficiency_cores": ecores,
        "os": f"{platform.system()} {platform.release()}",
        "frame_count": len(frames),
        # Median across frames, so a single unlucky scheduling window doesn't
        # become the headline figure.
        "median_tick_to_book_p50": p50s[mid],
        "median_service_p50": svc[mid],
        "median_mps": mps[mid],
        "frames": frames,
    }

    with open(args.out, "w") as fh:
        json.dump(doc, fh, separators=(",", ":"))

    import os
    size = os.path.getsize(args.out) / 1024
    print(f"Wrote {args.out}  ({len(frames)} frames, {size:.0f} KB)")
    print(f"  hardware      {doc['hardware']}")
    if pcores:
        print(f"  cores         {pcores}P / {ecores}E")
    print(f"  tick-to-book  {doc['median_tick_to_book_p50']} ns (median of frame p50s)")
    print(f"  book apply    {doc['median_service_p50']} ns")
    print(f"  throughput    {doc['median_mps']/1e6:.2f} M msg/s")
    print("\nCommit this next to dashboard.py and redeploy.")


if __name__ == "__main__":
    main()
