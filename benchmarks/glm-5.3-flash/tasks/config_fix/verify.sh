#!/bin/bash
set -e
python3 - <<'PY'
import json
d=json.load(open('config.json'))
assert d=={"server":"edge-01","port":8443,"ssl":True,"features":["cache","tls","http3"]}, d
print("PY OK")
PY
echo OK
