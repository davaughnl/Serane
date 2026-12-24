#!/bin/bash
set -e
python3 - <<'PY'
import re
src=open('server.log').read().splitlines()
expected=[l+'\n' for l in src if re.match(r'\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} ERROR ',l)]
got=open('errors.txt').readlines()
assert got==expected, f"got {len(got)} lines, expected {len(expected)}"
print("PY OK")
PY
grep -q 'service started' server.log || { echo "server.log modified"; exit 1; }
echo OK
