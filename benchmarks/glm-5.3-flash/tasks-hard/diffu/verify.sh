#!/bin/bash
set -e
[ -f out.diff ] || { echo "FAIL: out.diff missing"; exit 1; }
python3 - <<'PY'
import re, difflib
A=open('a.txt').read().split('\n')
B=open('b.txt').read().split('\n')
if A and A[-1]=='': A=A[:-1]
if B and B[-1]=='': B=B[:-1]
lines=open('out.diff').read().split('\n')
if lines and lines[-1]=='': lines=lines[:-1]
hdr=re.compile(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@$')
i=0; out=[]; posA=0; plus=0; minus=0; hunks=0; prev_end=0
while i < len(lines):
    m=hdr.match(lines[i])
    if not m: raise SystemExit('FAIL: bad hunk header line %d: %r' % (i+1, lines[i]))
    hunks+=1
    a1=int(m.group(1)); ac=int(m.group(2) or 1)
    b1=int(m.group(3)); bc=int(m.group(4) or 1)
    if a1 < 1 or b1 < 1: raise SystemExit('FAIL: header line numbers must be >= 1')
    i+=1
    cntA=0; cntB=0; body=[]
    while i < len(lines) and not hdr.match(lines[i]):
        L=lines[i]
        if L.startswith(' '): body.append((' ',L[1:])); cntA+=1; cntB+=1
        elif L.startswith('-'): body.append(('-',L[1:])); cntA+=1; minus+=1
        elif L.startswith('+'): body.append(('+',L[1:])); cntB+=1; plus+=1
        else: raise SystemExit('FAIL: bad diff line %r' % L)
        i+=1
    if (cntA,cntB)!=(ac,bc):
        raise SystemExit('FAIL: header counts (%d,%d) != body (%d,%d)' % (ac,bc,cntA,cntB))
    if a1-1 < prev_end: raise SystemExit('FAIL: hunks overlap or are out of order')
    out.extend(A[prev_end:a1-1])
    posA = a1 - 1
    if b1 != len(out)+1: raise SystemExit('FAIL: B-side start %d != expected %d' % (b1, len(out)+1))
    for tag,text in body:
        if tag==' ':
            if posA>=len(A) or A[posA]!=text: raise SystemExit('FAIL: context mismatch at A line %d' % (posA+1,))
            out.append(text); posA+=1
        elif tag=='-':
            if posA>=len(A) or A[posA]!=text: raise SystemExit('FAIL: deletion mismatch at A line %d' % (posA+1,))
            posA+=1
        else:
            out.append(text)
    prev_end=a1-1+cntA
if posA < len(A): raise SystemExit('FAIL: diff does not consume all of A')
if out != B: raise SystemExit('FAIL: applying the diff does not reconstruct B')
if hunks != 2: raise SystemExit('FAIL: expected exactly 2 hunks (merge rule), got %d' % hunks)
sm=difflib.SequenceMatcher(a=A,b=B,autojunk=False)
ref=0
for tag,i1,i2,j1,j2 in sm.get_opcodes():
    if tag=='replace': ref+=(i2-i1)+(j2-j1)
    elif tag=='delete': ref+=i2-i1
    elif tag=='insert': ref+=j2-j1
if plus+minus > ref+2: raise SystemExit('FAIL: diff not minimal: %d changed lines vs reference %d' % (plus+minus, ref))
print('PY OK')
PY
echo OK
