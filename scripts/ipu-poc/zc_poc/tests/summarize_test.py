# SPDX-License-Identifier: Apache-2.0
"""summarize.py must reject a cell whose PCM counters are missing."""

# Standard
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent.parent


def _write_run(d: Path, with_pcm: bool) -> None:
    lines = []
    for t in range(40):
        lines.append(f"ts {1000 + t}.0")
        if with_pcm and t % 5 == 0:
            for sock in ("0", "1"):
                for direc in ("read", "write"):
                    lines.append(
                        "pcm_memory_bandwidth_megabytes_per_second"
                        f'{{socket="{sock}",direction="{direc}"}} 100.0'
                    )
                    for cls in ("hit", "miss", "total"):
                        lines.append(
                            "pcm_pcie_bandwidth_bytes_per_second"
                            f'{{socket="{sock}",direction="{direc}",'
                            f'classification="{cls}"}} 1000.0'
                        )
            lines += [
                "pcm_memory_collector_success 1",
                f"pcm_memory_collector_timestamp_seconds {1000 + t}",
                "pcm_pcie_collector_success 1",
                f"pcm_pcie_collector_timestamp_seconds {1000 + t}",
            ]
        lines.append("cpu64 10 0 10 1000 0 0 0 0 0 0")
        lines.append(f"blk nvme0n1 0 0 {t * 2048} 0 0 0 0 0 0 0 0")
    (d / "samples.txt").write_text("\n".join(lines) + "\n")
    (d / "markers.txt").write_text(
        "idle_start 1000.0\nidle_end 1018.0\ncell_start 1020.0\ncell_end 1039.0\n"
    )


def _run(d: Path) -> subprocess.CompletedProcess:
    return subprocess.run(
        [
            sys.executable,
            str(HERE / "baseline" / "summarize.py"),
            str(d),
            "--socket-cpus",
            "64",
            "--skip-head",
            "1",
            "--skip-tail",
            "1",
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def main() -> None:
    """Without PCM samples the cell is reported invalid and the run fails."""
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        _write_run(d, with_pcm=False)
        r = _run(d)
        assert r.returncode != 0, r.stdout
        assert "invalid" in (r.stdout + r.stderr).lower(), r.stdout
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        _write_run(d, with_pcm=True)
        r = _run(d)
        assert r.returncode == 0, r.stdout + r.stderr
    print("summarize_test: ok")


if __name__ == "__main__":
    main()
