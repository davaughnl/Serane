#!/bin/bash
set -e
python3 - <<'PY'
import json
d=json.load(open('tables.json'))
expected=[
 {"headers":["id","name","notes"],"align":[None,"center","right"],
  "rows":[["1","alpha","plain"],["2","be|ta","has escaped pipe"],["3","gamma",""]]},
 {"headers":["left","center","right"],"align":["left","center","right"],
  "rows":[["x","y","z"]]},
 {"headers":["a","b"],"align":[None,None],
  "rows":[["one","two"],["three",""],["","last"]]},
]
assert d==expected, json.dumps(d,indent=1)
assert list(d[0].keys())==["headers","align","rows"]
raw=open('tables.md').read()
assert 'be\\|ta' in raw and 'escaped pipe' in raw
print('PY OK')
PY
echo OK
