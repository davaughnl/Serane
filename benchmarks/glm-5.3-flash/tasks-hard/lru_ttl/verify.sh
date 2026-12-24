#!/bin/bash
set -e
python3 - <<'PY'
import sys
sys.path.insert(0, '.')
from cache import Cache

t=[0]; now=lambda: t[0]
c=Cache(2, time_fn=now)
c.put('a',1,ttl=10)
assert len(c)==1
t[0]=1; c.put('b',2)
t[0]=2
assert c.get('a')==1
t[0]=3; c.put('c',3)
assert c.get('b') is None
assert c.get('a')==1 and c.get('c')==3
t[0]=12
assert c.get('a') is None
assert len(c)==1
t[0]=13; c.put('d',4)
assert len(c)==2
t[0]=20
assert c.get('c')==3
assert c.purge()==0
t[0]=30; c.put('e',5,ttl=5)
assert c.get('d') is None
assert len(c)==2
t[0]=36
assert len(c)==1
assert c.purge()==1
assert len(c)==1
assert c.get('c')==3
d2=Cache(2, time_fn=now)
t[0]=100; d2.put('p1',1)
t[0]=101; d2.put('p2',2)
t[0]=102; d2.put('p1',10)
t[0]=103; d2.put('p3',3)
assert d2.get('p2') is None
assert d2.get('p1')==10
t[0]=40; c.put('c',99,ttl=100)
t[0]=50; c.put('z',7)
t[0]=139
assert c.get('c')==99
t[0]=141
assert c.get('c') is None
assert len(Cache(3))==0
for bad in (0,-1,'2'):
    try:
        Cache(bad); raise SystemExit('FAIL: Cache(%r) did not raise ValueError' % (bad,))
    except ValueError: pass
for bad in (0,-5,'x'):
    try:
        c.put('k',1,ttl=bad); raise SystemExit('FAIL: ttl=%r did not raise ValueError' % (bad,))
    except ValueError: pass
print('PY OK')
PY
echo OK
