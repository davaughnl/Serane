#!/bin/bash
set -e
python3 - <<'PY'
import json
d=json.load(open('data.json'))
expected=[{"id":3,"name":"widget","qty":10,"price":2.5},
          {"id":1,"name":"gadget","qty":7,"price":19.99},
          {"id":2,"name":"gizmo","qty":0,"price":5}]
assert d==expected, f"got {d!r}"
print("PY OK")
PY
grep -q 'widget' data.csv || { echo "data.csv modified"; exit 1; }
echo OK
