#!/bin/bash
set -e
python3 - <<'PY'
import sys
sys.path.insert(0, '.')
from limiter import SlidingWindowLimiter

L=SlidingWindowLimiter(2, 10)
for now,exp in [(0,True),(1,True),(2,False),(3,False),(12,True),(13,True),(14,False)]:
    got=L.allow('k',now)
    assert got==exp, ('seq1', now, got, exp)
L2=SlidingWindowLimiter(1, 10)
for now,exp in [(0,True),(10,True),(11,False),(20,True)]:
    got=L2.allow('j',now)
    assert got==exp, ('boundary', now, got, exp)
L3=SlidingWindowLimiter(1, 5)
assert L3.allow('a',0) is True
assert L3.allow('b',0) is True
assert L3.allow('a',1) is False
assert L3.allow('b',1) is False
assert L3.allow('a',6) is True
L4=SlidingWindowLimiter(2, 10)
for now,exp in [(0,True),(0.5,True),(1,False),(1.5,False),(2,False),(10.5,True),(10.6,True),(10.7,False)]:
    got=L4.allow('m',now)
    assert got==exp, ('seq2', now, got, exp)
print('PY OK')
PY
echo OK
