#!/bin/bash
set -e
TD=$(cd "$(dirname "$0")" && pwd)
fail() { echo "FAIL: $1"; exit 1; }
reset() { cp "$TD/todo-old.json" todo.json; }
# 1. list on old file: unchanged file, new format
reset
OUT=$(python3 todo.py list) || fail "list failed"
[ "$OUT" = $'1 [ ] buy milk (p2)\n2 [x] call mom (p2)' ] || fail "list output: [$OUT]"
python3 - <<'PY' || fail "list modified todo.json"
import json,hashlib,sys
d=json.load(open('todo.json'))
assert d==[{"id":1,"title":"buy milk","done":False},{"id":2,"title":"call mom","done":True}], d
assert 'priority' not in d[0]
PY
# 2. add with priority upgrades the file
OUT=$(python3 todo.py add "pay rent" --priority 1) || fail "add failed"
[ "$OUT" = "added 3" ] || fail "add output: [$OUT]"
python3 - <<'PY' || fail "file after add wrong"
import json
d=json.load(open('todo.json'))
assert d==[
 {"id":1,"title":"buy milk","done":False,"priority":2},
 {"id":2,"title":"call mom","done":True,"priority":2},
 {"id":3,"title":"pay rent","done":False,"priority":1}], d
assert all(isinstance(e["priority"],int) for e in d)
PY
# 3. list sorted by priority,id
OUT=$(python3 todo.py list) || fail "list 2 failed"
[ "$OUT" = $'3 [ ] pay rent (p1)\n1 [ ] buy milk (p2)\n2 [x] call mom (p2)' ] || fail "sorted list: [$OUT]"
# 4. top 2 (done excluded)
OUT=$(python3 todo.py top 2) || fail "top failed"
[ "$OUT" = $'3 [ ] pay rent (p1)\n1 [ ] buy milk (p2)' ] || fail "top 2: [$OUT]"
# 5. done keeps priorities
python3 todo.py done 3 || fail "done failed"
python3 - <<'PY' || fail "file after done wrong"
import json
d=json.load(open('todo.json'))
assert d[2]=={"id":3,"title":"pay rent","done":True,"priority":1}, d[2]
assert all("priority" in e for e in d)
PY
# 6. top 5 -> only not-done left
OUT=$(python3 todo.py top 5) || fail "top 5 failed"
[ "$OUT" = "1 [ ] buy milk (p2)" ] || fail "top 5: [$OUT]"
# 7. top 0
OUT=$(python3 todo.py top 0) || fail "top 0 failed"
[ -z "$OUT" ] || fail "top 0 output: [$OUT]"
# 8. invalid priority leaves file untouched
reset
python3 - <<'PY'
import hashlib
open('/tmp/todo-sha','w').write(hashlib.sha256(open('todo.json','rb').read()).hexdigest())
PY
ERR=$(python3 todo.py add "x" --priority 9 2>&1 >/dev/null) && rc=0 || rc=$?
[ $rc -eq 2 ] || fail "invalid priority exit: $rc"
[ "$ERR" = "error: priority must be 1, 2 or 3" ] || fail "invalid priority stderr: [$ERR]"
CUR=$(python3 - <<'PY'
import hashlib
print(hashlib.sha256(open('todo.json','rb').read()).hexdigest())
PY
)
OLD=$(cat /tmp/todo-sha)
[ "$CUR" = "$OLD" ] || fail "invalid priority modified todo.json"
# 9. bad top count
ERR=$(python3 todo.py top -1 2>&1 >/dev/null) && rc=0 || rc=$?
[ $rc -eq 2 ] || fail "top -1 exit: $rc"
[ "$ERR" = "error: bad count" ] || fail "top -1 stderr: [$ERR]"
ERR=$(python3 todo.py top abc 2>&1 >/dev/null) && rc=0 || rc=$?
[ $rc -eq 2 ] || fail "top abc exit: $rc"
# 10. add default priority
reset
OUT=$(python3 todo.py add "plain") || fail "plain add failed"
[ "$OUT" = "added 3" ] || fail "plain add output: [$OUT]"
python3 - <<'PY' || fail "default priority wrong"
import json
d=json.load(open('todo.json'))
assert d[2]["priority"]==2, d[2]
PY
echo OK
