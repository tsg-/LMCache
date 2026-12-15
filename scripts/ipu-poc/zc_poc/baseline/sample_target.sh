#!/bin/bash
# Sample target-side counters once a second: the PCM node_exporter textfiles
# (DRAM read/write per socket, PCIe read/write LLC hit/miss), per-CPU
# /proc/stat, and block stats for the given namespaces. Read-only.
#
# Usage: sample_target.sh <outdir> <duration_s> <block dev>...
set -eu
out=$1 dur=$2
shift 2
tf=/var/lib/node_exporter/textfile
mkdir -p "$out"
end=$(( $(date +%s) + dur ))
while [ "$(date +%s)" -lt "$end" ]; do
  {
    echo "ts $(date +%s.%N)"
    grep -hv '^#' "$tf/pcm_memory.prom" "$tf/pcm_pcie.prom"
    grep -E '^cpu[0-9]+ ' /proc/stat
    for d in "$@"; do echo "blk $d $(cat /sys/block/$d/stat)"; done
  } >> "$out/samples.txt"
  sleep 1
done
