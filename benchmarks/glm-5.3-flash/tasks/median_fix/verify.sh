#!/bin/bash
set -e
python3 - <<'PY'
from median import median
assert median([3,1,2]) == 2
assert median([4,1,3,2]) == 2.5
assert median([5]) == 5
assert median([2,4]) == 3
assert median([10,2,7,100,3]) == 7
try:
    median([])
    raise SystemExit("FAIL: no ValueError")
except ValueError:
    pass
print("PY OK")
PY
[ "$(python3 median.py 3 1 2)" = "2" ] || { echo "CLI odd failed"; exit 1; }
[ "$(python3 median.py 4 1 3 2)" = "2.5" ] || { echo "CLI even failed"; exit 1; }
echo OK
