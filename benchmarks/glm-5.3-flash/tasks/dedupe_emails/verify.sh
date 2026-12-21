#!/bin/bash
set -e
python3 - <<'PY'
import re
txt=open('input.txt').read()
addrs=sorted({m.lower() for m in re.findall(r'[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}',txt)})
got=open('emails.txt').read()
assert got==''.join(a+'\n' for a in addrs), (got, addrs)
print("PY OK")
PY
grep -q 'Alice.Example@Example.COM' input.txt || { echo "input.txt modified"; exit 1; }
echo OK
