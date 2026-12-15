#!/bin/bash
# Kernel nvmet-rdma baseline (read-only unless RW writes) for zc_poc (design doc Plan step 1).
# An initiator reads the namespaces one target IPU exports, O_DIRECT and
# fio --readonly, while the target samples PCM, CPU and block counters.
# Nothing is written to any device.
#
# Usage: run_baseline.sh <initiator> <target> <outdir-name>
#   INIT_DEVS   initiator block devs (default nvme2n1..nvme2n4)
#   TGT_DEVS    target namespaces behind them (default nvme10n1 nvme12n1 nvme13n1 nvme14n1)
#   INIT_NODE   NUMA node for fio on the initiator (default 1)
#   CELL_SEC    seconds per cell (default 60)
#   CELLS       ";"-separated "name bs jobs_per_dev iodepth" cells
#   RW          fio --rw (default randread); anything else writes the devices
set -eu
init=$1 tgt=$2 name=$3
RW=${RW:-randread}
# A write workload must name its devices explicitly and list every target
# namespace in DISPOSABLE; it never falls back to the default (corpus) list.
case $RW in read | randread) ;; *)
  if [ -z "${INIT_DEVS:-}" ] || [ -z "${TGT_DEVS:-}" ] || [ -z "${DISPOSABLE:-}" ]; then
    echo "error: RW=$RW needs explicit INIT_DEVS, TGT_DEVS and DISPOSABLE (disposable devices only)" >&2
    exit 2
  fi
  for d in $TGT_DEVS; do
    case " $DISPOSABLE " in *" $d "*) ;; *)
      echo "error: $d is in TGT_DEVS but not in DISPOSABLE (disposable devices only)" >&2
      exit 2 ;;
    esac
  done ;;
esac
INIT_DEVS=${INIT_DEVS:-"nvme2n1 nvme2n2 nvme2n3 nvme2n4"}
TGT_DEVS=${TGT_DEVS:-"nvme10n1 nvme12n1 nvme13n1 nvme14n1"}
INIT_NODE=${INIT_NODE:-1}
CELL_SEC=${CELL_SEC:-60}
ro=""
case $RW in read | randread) ro=--readonly ;; esac
here=$(cd "$(dirname "$0")" && pwd)
tdir=${ZC_ROOT:-/root/zc_poc}/$name
idir=${ZC_ROOT:-/root/zc_poc}/$name

# cell: name bs jobs_per_dev iodepth
IFS=";" read -r -a cells <<< "${CELLS:-rr64k 64k 4 32;rr1m 1m 2 16}"
total=$(( 75 + ${#cells[@]} * (CELL_SEC + 20) ))

ssh "$tgt" "mkdir -p $tdir"
scp -q "$here/sample_target.sh" "$tgt:$tdir/"
ssh "$tgt" "cd $tdir && (nohup ./sample_target.sh $tdir $total $TGT_DEVS > sampler.log 2>&1 & echo \$! > sampler.pid)"
mark() { ssh "$tgt" "echo \"$1 \$(date +%s.%N)\" >> $tdir/markers.txt"; }

ssh "$init" "mkdir -p $idir"
mark idle_start; sleep 60; mark idle_end
for c in "${cells[@]}"; do
  set -- $c
  cname=$1 bs=$2 jobs=$3 qd=$4
  jobargs=""
  for d in $INIT_DEVS; do jobargs+=" --name=$d --filename=/dev/$d"; done
  mark "${cname}_start"
  ssh "$init" "numactl -N $INIT_NODE -m $INIT_NODE fio $ro --direct=1 \
    --ioengine=io_uring --rw=$RW --bs=$bs --numjobs=$jobs --iodepth=$qd \
    --time_based --runtime=$CELL_SEC --ramp_time=5 --group_reporting \
    --randrepeat=0 --norandommap --output-format=json \
    --output=$idir/$cname.json $jobargs"
  mark "${cname}_end"
  sleep 10
done
ssh "$tgt" "kill \$(cat $tdir/sampler.pid) 2>/dev/null || true"
echo "target: $tgt:$tdir  initiator: $init:$idir"
