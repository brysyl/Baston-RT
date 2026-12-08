#!/usr/bin/env bash
set -euo pipefail

daemon=${1:?usage: smoke_test.sh /path/to/bastion_daemon}
output=$(mktemp)
trap 'rm -f "$output"' EXIT

timeout 10s "$daemon" --stress-test --json >"$output" 2>&1
python3 - "$output" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as stream:
    rows = [json.loads(line) for line in stream if line.startswith("{")]

summary = next(row for row in reversed(rows) if row.get("event") == "summary")
events = {row.get("event_type") for row in rows}
assert summary["safe_state"], summary
assert summary["faults"] >= 1, summary
assert summary["recovery_count"] >= 1, summary
assert summary["poll_samples"] > 0, summary
assert {2, 4, 5}.issubset(events), events
print("stress smoke test passed")
PY
