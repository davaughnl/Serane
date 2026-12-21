#!/bin/bash
set -e
python3 - <<'PY'
import json
d=json.load(open('resolved.json'))
expected={"A1":10,"A2":20,"A3":30,"B1":50,"B2":"#REF","C1":"#DIV0","C2":"#DIV0",
          "D1":"#CYCLE","D2":"#CYCLE","D3":"#CYCLE","E1":60,"E2":"#REF"}
assert d==expected, json.dumps(d,indent=1)
src=json.load(open('sheet.json'))
assert src["A2"]=="=A1*2"
print('PY OK')
PY
echo OK
