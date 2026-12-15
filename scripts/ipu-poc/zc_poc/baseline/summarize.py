#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Summarize a zc_poc target baseline: DRAM, PCIe and CPU per payload byte."""

# Standard
from collections import defaultdict
from pathlib import Path
import argparse
import json
import re

_PCM = re.compile(r"^(pcm_\w+)(?:\{([^}]*)\})?\s+(\S+)$")
_USER_HZ = 100


def _parse_cpuset(text: str) -> set[int]:
    cpus: set[int] = set()
    for part in text.split(","):
        lo, _, hi = part.partition("-")
        cpus.update(range(int(lo), int(hi or lo) + 1))
    return cpus


def _read_markers(path: Path) -> dict[str, float]:
    return {
        k: float(v) for k, v in (ln.split() for ln in path.read_text().splitlines())
    }


def _read_samples(path: Path) -> list[dict]:
    """Return one dict per sample: ts, pcm {(name, labels): value}, cpu, blk."""
    samples: list[dict] = []
    cur: dict = {}
    for ln in path.read_text().splitlines():
        if ln.startswith("ts "):
            cur = {"ts": float(ln.split()[1]), "pcm": {}, "cpu": {}, "blk": {}}
            samples.append(cur)
        elif ln.startswith("cpu"):
            f = ln.split()
            cur["cpu"][int(f[0][3:])] = [int(x) for x in f[1:]]
        elif ln.startswith("blk "):
            f = ln.split()
            cur["blk"][f[1]] = int(f[4]) + int(f[8])  # sectors read + sectors written
        elif m := _PCM.match(ln):
            cur["pcm"][(m.group(1), m.group(2) or "")] = float(m.group(3))
    return samples


def _window(samples: list[dict], t0: float, t1: float) -> dict:
    """Average PCM over distinct successful collector samples in [t0, t1];
    difference CPU and block counters between the first and last sample."""
    inside = [s for s in samples if t0 <= s["ts"] <= t1]
    if len(inside) < 2 or inside[-1]["ts"] <= inside[0]["ts"]:
        raise MissingCounter(f"only {len(inside)} samples in the window")
    first, last = inside[0], inside[-1]
    dt = last["ts"] - first["ts"]

    pcm_sum: dict = defaultdict(float)
    seen: set = set()
    for s in inside:
        p = s["pcm"]
        for kind in ("memory", "pcie"):
            ok = p.get((f"pcm_{kind}_collector_success", ""), 0.0) == 1.0
            stamp = p.get((f"pcm_{kind}_collector_timestamp_seconds", ""))
            if not ok or stamp is None or (kind, stamp) in seen:
                continue
            seen.add((kind, stamp))
            for (name, labels), v in p.items():
                if name.startswith(f"pcm_{kind}_bandwidth"):
                    pcm_sum[(name, labels)] += v
    counts = {k: sum(1 for kk, _ in seen if kk == k) for k in ("memory", "pcie")}
    pcm = {
        key: v / counts["memory" if "memory" in key[0] else "pcie"]
        for key, v in pcm_sum.items()
    }

    cpu = {
        c: [b - a for a, b in zip(first["cpu"][c], last["cpu"][c], strict=True)]
        for c in last["cpu"]
    }
    payload = sum(last["blk"][d] - first["blk"][d] for d in last["blk"]) * 512 / dt
    return {"dt": dt, "pcm": pcm, "cpu": cpu, "payload_Bps": payload, "pcm_n": counts}


def _cores(cpu: dict, cpus: set[int], dt: float) -> dict[str, float]:
    # /proc/stat: user nice system idle iowait irq softirq steal
    idx = {"user": (0, 1), "system": (2,), "irq": (5,), "softirq": (6,)}
    return {
        k: sum(cpu[c][i] for c in cpus for i in ix) / _USER_HZ / dt
        for k, ix in idx.items()
    }


class MissingCounter(Exception):
    """A required PCM counter is absent from every valid sample of a window."""


MIN_PCM_SAMPLES = 3


def _pcm_val(pcm: dict, name: str, **labels: str) -> float:
    for (n, lab), v in pcm.items():
        if n == name and all(f'{k}="{val}"' in lab for k, val in labels.items()):
            return v
    raise MissingCounter(f"{name} {labels}")


def main() -> None:
    """Print a per-cell table and write summary.json next to the samples."""
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("run_dir", type=Path, help="dir with samples.txt and markers.txt")
    ap.add_argument("--socket", default="1", help="socket of the IPU and drives")
    ap.add_argument("--socket-cpus", default="64-127,192-255")
    ap.add_argument("--fio-dir", type=Path, help="dir with <cell>.json from fio")
    ap.add_argument(
        "--poll-cpus",
        help="frontend and blkd CPUs, for runs whose <cell>.fe.json predates "
        "the cpu fields (comma list)",
    )
    ap.add_argument("--skip-head", type=float, default=10.0)
    ap.add_argument("--skip-tail", type=float, default=2.0)
    args = ap.parse_args()

    markers = _read_markers(args.run_dir / "markers.txt")
    samples = _read_samples(args.run_dir / "samples.txt")
    cpus = _parse_cpuset(args.socket_cpus)
    sock = args.socket

    cells = [k[: -len("_start")] for k in markers if k.endswith("_start")]
    win_cells = [c for c in cells if c == "idle"] + [c for c in cells if c != "idle"]
    win = {}
    for c in win_cells:
        try:
            win[c] = _window(
                samples,
                markers[f"{c}_start"] + args.skip_head,
                markers[f"{c}_end"] - args.skip_tail,
            )
        except MissingCounter as e:
            if c == "idle":
                print(f"idle window invalid: {e}")
                raise SystemExit(2) from e
            win[c] = {"error": str(e)}
    idle = win["idle"]

    def metrics(w: dict) -> dict[str, float]:
        n = w["pcm_n"]
        if min(n["memory"], n["pcie"]) < MIN_PCM_SAMPLES:
            raise MissingCounter(f"only {n['memory']}/{n['pcie']} valid PCM samples")
        m = {
            f"dram_{d}_Bps": _pcm_val(
                w["pcm"],
                "pcm_memory_bandwidth_megabytes_per_second",
                socket=sock,
                direction=d,
            )
            * 1e6
            for d in ("read", "write")
        }
        for d in ("read", "write"):
            for cls in ("hit", "miss", "total"):
                m[f"pcie_{d}_{cls}_Bps"] = _pcm_val(
                    w["pcm"],
                    "pcm_pcie_bandwidth_bytes_per_second",
                    socket=sock,
                    direction=d,
                    classification=cls,
                )
        m.update({f"cores_{k}": v for k, v in _cores(w["cpu"], cpus, w["dt"]).items()})
        return m

    invalid: list[str] = []
    try:
        base = metrics(idle)
    except MissingCounter as e:
        print(f"idle window invalid: {e}")
        raise SystemExit(2) from e
    out: dict = {"socket": sock, "idle": base, "cells": {}}
    print(
        f"socket {sock}; idle DRAM r/w {base['dram_read_Bps'] / 1e9:.2f}/"
        f"{base['dram_write_Bps'] / 1e9:.2f} GB/s, cores "
        f"{sum(v for k, v in base.items() if k.startswith('cores_')):.2f}"
    )
    for c in cells:
        if c == "idle":
            continue
        w = win[c]
        try:
            if "error" in w:
                raise MissingCounter(w["error"])
            if w["payload_Bps"] <= 0:
                raise MissingCounter("no payload moved in the window")
            m = metrics(w)
        except MissingCounter as e:
            print(f"\n{c}: INVALID, {e}; no ratios reported")
            invalid.append(c)
            continue
        pay = w["payload_Bps"]
        net = {k: m[k] - base[k] for k in m}
        per = {k: v / pay for k, v in net.items() if k.endswith("_Bps")}
        cores = {k: v for k, v in net.items() if k.startswith("cores_")}
        fio_gbps = None
        if args.fio_dir and (args.fio_dir / f"{c}.json").exists():
            job = json.loads((args.fio_dir / f"{c}.json").read_text())["jobs"][0]
            fio_gbps = (job["read"]["bw_bytes"] + job["write"]["bw_bytes"]) * 8 / 1e9
        out["cells"][c] = {
            "payload_Gbps": pay * 8 / 1e9,
            "fio_Gbps": fio_gbps,
            "per_payload_byte": per,
            "net_cores": cores,
            "pcm_samples": w["pcm_n"],
        }
        gbps = pay * 8 / 1e9
        fio_txt = f"{fio_gbps:.1f}" if fio_gbps is not None else "none"
        pcm_n = w["pcm_n"]
        print(
            f"\n{c}: payload {gbps:.1f} Gb/s (fio {fio_txt}),"
            f" PCM samples mem/pcie {pcm_n['memory']}/{pcm_n['pcie']}"
        )
        dr, dw = per["dram_read_Bps"], per["dram_write_Bps"]
        print(
            f"  DRAM per payload byte: read {dr:.2f}, write {dw:.2f}, sum {dr + dw:.2f}"
        )
        for d in ("read", "write"):
            tot_d = per[f"pcie_{d}_total_Bps"]
            hit, miss = per[f"pcie_{d}_hit_Bps"], per[f"pcie_{d}_miss_Bps"]
            print(
                f"  PCIe {d} per payload byte: total {tot_d:.2f}"
                f" (hit {hit:.2f}, miss {miss:.2f})"
            )
        irq = cores["cores_irq"] + cores["cores_softirq"]
        fe_path = args.run_dir / f"{c}.fe.json"
        if fe_path.exists():
            # Busy-polling threads read 100% in /proc/stat, so their own
            # poll-loop TSC split is the work measure.
            fe = json.loads(fe_path.read_text())
            el = fe["elapsed_s"]
            poller, blkd = fe["poller_busy_s"] / el, fe["blkd"]["busy_s"] / el
            if "blkd_cpus" in fe:
                poll = {fe["cpu"], *fe["blkd_cpus"]}
            elif args.poll_cpus:
                poll = _parse_cpuset(args.poll_cpus)
            else:
                poll = set()
            if poll:
                # Work = poll-loop work of the pinned threads plus everything
                # /proc/stat charges to the other CPUs of the socket.
                rest = cpus - poll
                other = sum(_cores(w["cpu"], rest, w["dt"]).values()) - sum(
                    _cores(idle["cpu"], rest, idle["dt"]).values()
                )
                # A negative "other" means less background load than idle: noise.
                work = poller + blkd + max(other, 0.0)
                note = f"poll loops {poller + blkd:.2f} + other CPUs {other:+.2f}"
            else:
                work = poller + blkd + irq
                note = "approximate: no poll CPU list"
            out["cells"][c]["work_cores"] = work
            print(
                f"  zc work cores {work:.2f} ({note});"
                f" {work / gbps * 100:.2f} per 100 Gb/s"
            )
        tot = sum(cores.values())
        print(
            f"  occupied cores (/proc/stat) {tot:.2f} = "
            + ", ".join(f"{k[6:]} {v:.2f}" for k, v in cores.items())
            + f"; {tot / (pay * 8 / 1e9) * 100:.2f} cores per 100 Gb/s"
        )
    out["invalid_cells"] = invalid
    (args.run_dir / "summary.json").write_text(json.dumps(out, indent=2))
    if invalid:
        raise SystemExit(2)


if __name__ == "__main__":
    main()
