#!/bin/bash
# Local checks of the runner guards: write workloads must name disposable
# devices explicitly and fail before contacting any host.
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
fails=0
expect_refusal() {  # name, command...
  local name=$1; shift
  out=$(TGT=nohost.invalid CLI=nohost.invalid "$@" 2>&1); rc=$?
  if [ $rc != 0 ] && echo "$out" | grep -q "disposable"; then echo "PASS $name"
  else echo "FAIL $name (rc=$rc): $out"; fails=$((fails + 1)); fi
}
expect_refusal "run_rig PUT without WRITE_NS" env OP=put "$here/run_rig.sh" guard
expect_refusal "run_rig PUT with WRITE_NS but no DISPOSABLE" env OP=put WRITE_NS=/dev/x "$here/run_rig.sh" guard
expect_refusal "run_baseline write without DISPOSABLE" env RW=randwrite "$here/baseline/run_baseline.sh" a b guard
expect_refusal "run_baseline write with default devices" env RW=randwrite DISPOSABLE=nvme10n3 "$here/baseline/run_baseline.sh" a b guard
[ $fails = 0 ] && echo "guard_test: all passed"
exit $((fails > 0))
