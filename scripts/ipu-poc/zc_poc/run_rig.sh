#!/bin/bash
# zc_poc GET cells on the MMG rig, sampled the same way as the nvmet baseline
# (baseline/sample_target.sh + baseline/summarize.py). Read-only on the media.
#
# Usage: run_rig.sh <outdir-name>
#   CELLS  ";"-separated "name mode obj_size inflight_bytes blkd_cpus [extra frontend args]"
#          blkd_cpus is a comma list; its length is the number of blkd workers
#   Host and device settings below can be overridden from the environment.
set -eu
name=$1
TGT=${TGT:-mmgt} CLI=${CLI:-mmgi0}
TGT_DEV=${TGT_DEV:-rocep192s0f0} CLI_DEV=${CLI_DEV:-rocep134s0f0} GID=${GID:-1}
TGT_IP=${TGT_IP:-200.0.6.2}
NS=${NS:-/dev/nvme10n1,/dev/nvme12n1,/dev/nvme13n1,/dev/nvme14n1}
FE_CPU=${FE_CPU:-65} CLI_CPU=${CLI_CPU:-63}
OP=${OP:-get}  # put adds --allow-write
# A PUT run writes raw extents. It must name the namespaces it may destroy
# twice, in WRITE_NS and in DISPOSABLE, and never falls back to the default
# (corpus) list. The frontend also refuses held, mounted or exported devices.
if [ "$OP" = put ]; then
  if [ -z "${WRITE_NS:-}" ] || [ -z "${DISPOSABLE:-}" ]; then
    echo "error: OP=put needs WRITE_NS and DISPOSABLE, explicit comma lists of disposable namespaces" >&2
    exit 2
  fi
  for d in $(echo "$WRITE_NS" | tr ',' ' '); do
    case ",$DISPOSABLE," in *",$d,"*) ;; *)
      echo "error: $d is in WRITE_NS but not in DISPOSABLE (disposable namespaces only)" >&2
      exit 2 ;;
    esac
  done
  NS=$WRITE_NS
fi
QPS=${QPS:-4} RING=${RING:-4096} POOL=${POOL:-1G} DUR=${DUR:-60} VERIFY=${VERIFY:-1000}
CELLS=${CELLS:-"zc64k-32m-ipc ipc 64K 32M 67;zc64k-32m-inproc inproc 64K 32M 67;zc64k-128m-ipc ipc 64K 128M 67;zc1m-32m-ipc ipc 1M 32M 67;zc1m-32m-inproc inproc 1M 32M 67;zc1m-128m-ipc ipc 1M 128M 67"}
R=${ZC_ROOT:-/root/zc_poc}  # rig working directory
B=$R/src/build
out=$R/$name
here=$(cd "$(dirname "$0")" && pwd)
IFS=";" read -r -a cells <<< "$CELLS"
total=86400  # the sampler runs until it is stopped below

tgt_devs=$(echo "$NS" | tr ',' '\n' | xargs -n1 basename | tr '\n' ' ')
ns_bytes=$(ssh "$TGT" "for d in $(echo "$NS" | tr ',' ' '); do blockdev --getsize64 \$d; done | sort -n | head -1")
nns=$(echo "$NS" | tr ',' '\n' | wc -l)

ssh "$TGT" "mkdir -p $out"
ssh "$CLI" "mkdir -p $out"
scp -q "$here/baseline/sample_target.sh" "$TGT:$out/"
ssh "$TGT" "cd $out && (nohup ./sample_target.sh $out $total $tgt_devs > sampler.log 2>&1 < /dev/null & echo \$! > sampler.pid)"
mark() { ssh "$TGT" "echo \"$1 \$(date +%s.%N)\" >> $out/markers.txt"; }

mark idle_start; sleep 60; mark idle_end
for c in "${cells[@]}"; do
  read -r cname mode obj inflight pcpus extra <<< "$c"
  nw=$(echo "$pcpus" | tr ',' '\n' | wc -l)
  case $obj in
    *[Kk]) objb=$(( ${obj%[Kk]} << 10 )) ;;
    *[Mm]) objb=$(( ${obj%[Mm]} << 20 )) ;;
    *) objb=$obj ;;
  esac
  keys=$(( ns_bytes / objb * nns ))
  sock=$out/$cname.sock
  ssh "$TGT" "rm -f $sock $out/$cname.fe.*; \
    if [ $mode = ipc ]; then (nohup timeout $((DUR + 300)) $B/zc_blkd --sock $sock --cpu $pcpus --json $out/$cname.blkd.json \
      > $out/$cname.blkd.log 2>&1 < /dev/null &); \
      for i in \$(seq 50); do [ -S $sock ] && break; sleep 0.1; done; fi; \
    (timeout $((DUR + 120)) $B/zc_frontend --dev $TGT_DEV --gid-idx $GID --listen $TGT_IP:7700 \
      --mode $mode --blkd $sock --ns $NS --slot-size $obj --pool-size $POOL --num-keys $keys \
      --ring-depth $RING --cq-depth $((RING * 2)) --cpu $FE_CPU --blkd-threads $nw --blkd-cpu $pcpus \
      --json $out/$cname.fe.json $([ "$OP" = put ] && echo --allow-write) ${extra:-} > $out/$cname.fe.log 2>&1 < /dev/null; \
      echo \$? > $out/$cname.fe.rc) > /dev/null 2>&1 < /dev/null &
    for i in \$(seq 600); do grep -q listening $out/$cname.fe.log 2>/dev/null && break; \
      test -f $out/$cname.fe.rc && break; sleep 0.1; done; tail -1 $out/$cname.fe.log"
  mark "${cname}_start"
  cli_rc=$(ssh "$CLI" "$B/zc_client --op $OP --dev $CLI_DEV --gid-idx $GID --server $TGT_IP:7700 --qps $QPS \
    --obj-size $obj --inflight-bytes $inflight --duration $DUR --verify $VERIFY --cpu $CLI_CPU \
    --json $out/$cname.cli.json > $out/$cname.cli.log 2>&1; echo \$?" || echo ssh-failed)
  mark "${cname}_end"
  fe_rc=$(ssh "$TGT" "for i in \$(seq 100); do test -f $out/$cname.fe.rc && break; sleep 0.2; done; \
    cat $out/$cname.fe.rc 2>/dev/null || echo missing" || echo ssh-failed)
  echo "$cname: client rc=$cli_rc frontend rc=$fe_rc"
  ssh "$CLI" "tail -1 $out/$cname.cli.log" || true
  ssh "$TGT" "tail -1 $out/$cname.fe.log" || true
  [ "$cli_rc" = 0 ] && [ "$fe_rc" = 0 ] || failed="${failed:-} $cname"
  sleep 10
done
ssh "$TGT" "kill \$(cat $out/sampler.pid) 2>/dev/null || true"
echo "target: $TGT:$out  client: $CLI:$out"
if [ -n "${failed:-}" ]; then
  echo "FAILED cells:$failed" >&2
  exit 1
fi
