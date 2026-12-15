#!/bin/bash
# End-to-end zc_poc test on a CX7 RoCEv2 pair (bmg0 target, bmg1 client).
# Scratch "namespaces" are pattern-filled files on the target, opened
# O_RDONLY | O_DIRECT. Checks GET correctness in ipc and inproc modes (CRC on
# the wire and the known byte pattern), BUSY on an exhausted pool, and the
# startup validation rules. Run from a host that can ssh to both.
#
# Env: TGT CLI TGT_DEV CLI_DEV GID TGT_IP SCRATCH RDIR
set -u
TGT=${TGT:-bmg0} CLI=${CLI:-bmg1}
TGT_DEV=${TGT_DEV:-mlx5_1} CLI_DEV=${CLI_DEV:-rocep153s0f1} GID=${GID:-3}
TGT_IP=${TGT_IP:-192.168.200.3}
SCRATCH=${SCRATCH:-/mnt/myfilesystem/zc_e2e}
RDIR=${RDIR:-tsg/zc_poc}
here=$(cd "$(dirname "$0")/.." && pwd)
port=7790
fails=0

step() { printf '\n== %s\n' "$*"; }
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; fails=$((fails + 1)); }

for h in "$TGT" "$CLI"; do
  rsync -aq --delete --exclude build "$here/" "$h:$RDIR/" || exit 2
  ssh "$h" "make -s -C $RDIR" || exit 2
done

ns_mb=64
ssh "$TGT" "sudo mkdir -p $SCRATCH && for i in 0 1; do \
  sudo $RDIR/build/zc_mkpattern $SCRATCH/ns\$i \$i $((ns_mb << 20)); done" || exit 2
NS="$SCRATCH/ns0,$SCRATCH/ns1"
keys64k=$(( 2 * (ns_mb << 20) / 65536 ))

# run_case name "frontend args" "client args" -> sets FRC CRC_ and leaves logs
run_case() {
  local name=$1 fargs=$2 cargs=$3 pcpus=${4:-2} blkd=""
  port=$((port + 1))
  # Only --mode ipc uses the separate blkd process.
  case " $fargs " in *" --mode inproc "*) ;; *)
    blkd="(sudo timeout 60 build/zc_blkd --sock /tmp/zc_$name.sock --cpu $pcpus \
       --json /tmp/zc_$name.blkd.json > /tmp/zc_$name.blkd.log 2>&1 < /dev/null &) ; \
    for i in \$(seq 50); do [ -S /tmp/zc_$name.sock ] && break; sleep 0.1; done;" ;;
  esac
  # cd is its own statement: "cd && (...) &" would background a shell that
  # keeps ssh's stdout open, and ssh would wait for the frontend to exit.
  ssh "$TGT" "sudo rm -f /tmp/zc_$name.*; cd $RDIR || exit 1; \
    $blkd \
    (sudo timeout 60 build/zc_frontend --dev $TGT_DEV --gid-idx $GID \
       --listen $TGT_IP:$port --blkd /tmp/zc_$name.sock --ns $NS --blkd-cpu 2 \
       --cpu 4 --no-hugetlb --json /tmp/zc_$name.fe.json $fargs \
       > /tmp/zc_$name.fe.log 2>&1 < /dev/null; echo \$? > /tmp/zc_$name.fe.rc) > /dev/null 2>&1 < /dev/null &"
  ssh "$TGT" "for i in \$(seq 150); do grep -q listening /tmp/zc_$name.fe.log 2>/dev/null && break; \
    test -f /tmp/zc_$name.fe.rc && break; sleep 0.1; done"
  ssh "$CLI" "cd $RDIR && sudo timeout 60 build/zc_client --dev $CLI_DEV --gid-idx $GID \
    --server $TGT_IP:$port --cpu 4 --json /tmp/zc_$name.cli.json $cargs \
    > /tmp/zc_$name.cli.log 2>&1"
  CRC_=$?
  for i in $(seq 100); do
    ssh "$TGT" "test -f /tmp/zc_$name.fe.rc" && break
    sleep 0.2
  done
  FRC=$(ssh "$TGT" "cat /tmp/zc_$name.fe.rc 2>/dev/null || echo none")
}

jget() {  # host file python-expr
  ssh "$1" "python3 -c 'import json,sys; j=json.load(open(\"$2\")); print($3)'" 2>/dev/null
}

check_good_run() {
  local name=$1
  if [ "$CRC_" != 0 ] || [ "$FRC" != 0 ]; then
    fail "$name: client rc=$CRC_ frontend rc=$FRC"
    ssh "$CLI" "tail -5 /tmp/zc_$name.cli.log"; ssh "$TGT" "tail -5 /tmp/zc_$name.fe.log"
    return
  fi
  local gets bad pat
  gets=$(jget "$CLI" /tmp/zc_$name.cli.json 'j["ops_ok"]')
  bad=$(jget "$CLI" /tmp/zc_$name.cli.json 'j["verify"]["crc_mismatch"] + j["errors"]')
  pat=$(jget "$CLI" /tmp/zc_$name.cli.json 'j["verify"]["pattern_mismatch"]')
  if [ "${gets:-0}" -gt 0 ] && [ "$bad" = 0 ] && [ "$pat" = 0 ]; then
    pass "$name: ops=$gets"
  else
    fail "$name: ops=$gets crc+errors=$bad pattern=$pat"
  fi
}

step "ipc mode, 64 KiB, 2 QPs, random keys, CRC and pattern verify"
run_case ipc "--mode ipc --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200 --expect-pattern"
check_good_run ipc

step "inproc mode, same shape"
run_case inproc "--mode inproc --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200 --expect-pattern"
check_good_run inproc

step "inproc, fifo reuse, copy-payload, sequential keys"
run_case copy "--mode inproc --slot-size 64K --pool-size 8M --num-keys $keys64k --reuse fifo --copy-payload" \
  "--qps 1 --obj-size 64K --inflight-bytes 1M --duration 2 --pattern seq --verify 100 --expect-pattern"
check_good_run copy

step "ipc mode, 2 blkd workers"
run_case ipc2w "--mode ipc --blkd-threads 2 --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200 --expect-pattern" 2,6
check_good_run ipc2w

step "inproc mode, 2 blkd workers"
run_case inproc2w "--mode inproc --blkd-threads 2 --blkd-cpu 2,6 --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200 --expect-pattern"
check_good_run inproc2w

step "BUSY when the pool is exhausted (4 slots, 16 outstanding)"
run_case busy "--mode ipc --slot-size 64K --pool-size 256K --num-keys $keys64k" \
  "--qps 1 --obj-size 64K --inflight-bytes 1M --duration 2 --verify 50 --expect-pattern"
check_good_run busy
b=$(jget "$CLI" /tmp/zc_busy.cli.json 'j["busy"]')
[ "${b:-0}" -gt 0 ] && pass "busy: busy=$b" || fail "busy: expected BUSY replies, got ${b:-none}"

# Runs before the PUT cases, which overwrite the scratch pattern.
step "hugetlb pool smaller than a hugepage (1 MiB) is rounded, not rejected"
HP=/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
hp_saved=$(ssh "$TGT" "cat $HP")
trap 'ssh "$TGT" "echo $hp_saved | sudo tee $HP > /dev/null"' EXIT
ssh "$TGT" "echo $((hp_saved + 16)) | sudo tee $HP > /dev/null"
run_case huge1m "--mode ipc --slot-size 64K --pool-size 1M --num-keys $keys64k --hugetlb" \
  "--qps 1 --obj-size 64K --inflight-bytes 512K --duration 1 --verify 20 --expect-pattern"
check_good_run huge1m
ssh "$TGT" "echo $hp_saved | sudo tee $HP > /dev/null"
trap - EXIT

step "PUT, ipc mode: reserve, client WRITE, commit, NVMe write; verify by GET readback"
run_case put "--mode ipc --allow-write --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--op put --qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200"
check_good_run put

step "PUT, inproc mode, 2 blkd workers"
run_case put2w "--mode inproc --allow-write --blkd-threads 2 --blkd-cpu 2,6 --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--op put --qps 2 --obj-size 64K --inflight-bytes 2M --duration 3 --verify 200"
check_good_run put2w

step "PUT keys are immutable: a second PUT of a key is refused, not overwritten"
run_case putdup "--mode inproc --allow-write --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--op put --qps 1 --obj-size 64K --inflight-bytes 256K --duration 1 --keys 0:8 --verify 8"
ex=$(jget "$CLI" /tmp/zc_putdup.cli.json 'j["exists"]')
[ "$CRC_" = 0 ] && [ "${ex:-0}" -gt 0 ] && pass "duplicate PUTs refused: exists=$ex" \
  || fail "duplicate PUTs: client rc=$CRC_ exists=${ex:-none}"
check_good_run putdup

step "PUT rejected by a read-only frontend"
run_case putro "--mode inproc --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--op put --qps 1 --obj-size 64K --inflight-bytes 256K --duration 1"
ssh "$CLI" "grep -q read-only /tmp/zc_putro.cli.log" && [ "$CRC_" != 0 ] && pass "read-only PUT rejected" \
  || fail "read-only PUT: client rc=$CRC_ $(ssh "$CLI" tail -2 /tmp/zc_putro.cli.log)"

step "GET of keys never written returns NOKEY on a writable frontend"
run_case nokey "--mode inproc --allow-write --slot-size 64K --pool-size 8M --num-keys $keys64k" \
  "--op get --qps 1 --obj-size 64K --inflight-bytes 256K --duration 1"
nk=$(jget "$CLI" /tmp/zc_nokey.cli.json 'j["nokey"]')
[ "${nk:-0}" -gt 0 ] && [ "$CRC_" != 0 ] && pass "unwritten keys: nokey=$nk" \
  || fail "unwritten keys: client rc=$CRC_ nokey=${nk:-none}"

step "validation: ring depth below the slots it must cover"
ssh "$TGT" "cd $RDIR && sudo build/zc_frontend --dev $TGT_DEV --gid-idx $GID --listen $TGT_IP:7799 \
  --mode inproc --ns $NS --slot-size 64K --pool-size 2M --ring-depth 8 --num-keys 16 --no-hugetlb \
  > /tmp/zc_v1.log 2>&1"; rc=$?
ssh "$TGT" "grep -q ring-depth /tmp/zc_v1.log" && [ $rc != 0 ] && pass "ring-depth rejected" \
  || fail "ring-depth: rc=$rc $(ssh "$TGT" cat /tmp/zc_v1.log)"

step "validation: keys past the namespace size"
ssh "$TGT" "cd $RDIR && sudo build/zc_frontend --dev $TGT_DEV --gid-idx $GID --listen $TGT_IP:7799 \
  --mode inproc --ns $NS --slot-size 64K --pool-size 2M --num-keys $((keys64k + 2)) --no-hugetlb \
  > /tmp/zc_v2.log 2>&1"; rc=$?
ssh "$TGT" "grep -q 'past namespace' /tmp/zc_v2.log" && [ $rc != 0 ] && pass "key range rejected" \
  || fail "key range: rc=$rc $(ssh "$TGT" cat /tmp/zc_v2.log)"

step "validation: client object size differs from the slot size"
run_case mismatch "--mode inproc --slot-size 64K --pool-size 2M --num-keys 16" \
  "--qps 1 --obj-size 128K --inflight-bytes 256K --duration 1"
ssh "$CLI" "grep -q slot /tmp/zc_mismatch.cli.log" && [ "$CRC_" != 0 ] && pass "size mismatch rejected" \
  || fail "size mismatch: client rc=$CRC_ $(ssh "$CLI" tail -3 /tmp/zc_mismatch.cli.log)"

echo
[ $fails = 0 ] && echo "e2e_cx7: all passed" || echo "e2e_cx7: $fails failed"
exit $((fails > 0))
