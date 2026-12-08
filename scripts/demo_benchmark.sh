#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
build_dir=${BASTION_BUILD_DIR:-"$root/build-demo"}
output=$(mktemp)
trap 'rm -f "$output"' EXIT

printf '\033[1;36mBastion-RT | Codespaces benchmark + QNX deployment demo\033[0m\n'
printf '\033[0;90mBuilding optimized Linux binaries and auditing hot paths...\033[0m\n'
cmake -S "$root" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_dir" --parallel
"$root/scripts/audit_hotpath.sh" "$build_dir"

printf '\n\033[1;36mRunning 4 workers: 2 healthy, 1 jitter, 1 crash/restart\033[0m\n'
timeout 12s "$build_dir/bastion_daemon" \
    --stress-test --workers 4 --deadline-us 100000 --json >"$output" 2>&1

python3 - "$output" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as stream:
    rows = [json.loads(line) for line in stream if line.startswith("{")]

summary = next(row for row in reversed(rows) if row.get("event") == "summary")
events = [row for row in rows if "event_type" in row]
pending = {}
latencies = []
for event in events:
    worker = event["worker_id"]
    if event["event_type"] in (2, 4):
        pending.setdefault(worker, event["timestamp_ns"])
    elif event["event_type"] == 5 and worker in pending:
        latencies.append((event["timestamp_ns"] - pending.pop(worker)) / 1000)

def metric(name):
    return summary[name]

print("\033[1;32mVerified run summary\033[0m")
print("  poll latency (us): "
      f"min={metric('poll_min_us')} avg={metric('poll_avg_us')} "
      f"p99<={metric('poll_p99_us')} max={metric('poll_max_us')}")
print(f"  fault events: {metric('faults')}")
print(f"  recovered workers: {metric('recovery_count')}")
if latencies:
    print("  fault-to-restart latency (us): "
          f"min={min(latencies):.1f} avg={sum(latencies) / len(latencies):.1f} "
          f"max={max(latencies):.1f}")
else:
    print("  fault-to-restart latency (us): no recovery event observed")
print(f"  telemetry drops: {summary['telemetry_dropped']}")
assert summary["poll_samples"] > 0, summary
assert summary["recovery_count"] >= 1, summary
assert {2, 4, 5}.issubset({event["event_type"] for event in events}), events
PY

printf '\n\033[1;36mQNX SDP 8.0 / QEMU deployment checklist\033[0m\n'
cat <<'CHECKLIST'
1. In a licensed QNX SDP 8.0 host shell, set QNX_HOST and QNX_TARGET.
2. Select the QEMU guest architecture. For x86-64:
   cmake -S . -B build-qnx -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp80.cmake
   cmake --build build-qnx
3. Copy build-qnx/bastion_daemon and build-qnx/bastion_worker to the guest.
4. Boot the matching SDP 8.0 QEMU image using its BSP launch command.
5. In the guest run:
   ./bastion_daemon --help
   ./bastion_daemon --stress-test --workers 4 --json
6. Inspect /dev/bastion/status and /dev/bastion/telemetry in another guest shell.
7. Record compiler, BSP/image, QEMU command, and timing environment with results.

A Linux mock-header syntax check is not QNX compiler, QEMU, or certification evidence.
CHECKLIST
