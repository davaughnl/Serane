#!/bin/bash
set -e
fail() { echo "FAIL: $1"; exit 1; }
OUT1=$(python3 -m statsapp data.csv) || fail "module run failed (data.csv)"
EXP1=$'loaded 6 rows\ncomputed 6 stats\n== Report ==\ncount: 6\nmean: 14.00\nmin: 1.5\nmax: 40.25'
[ "$OUT1" = "$EXP1" ] || fail "output changed for data.csv: [$OUT1]"
OUT2=$(python3 -m statsapp data2.csv) || fail "module run failed (data2.csv)"
EXP2=$'loaded 3 rows\ncomputed 3 stats\n== Report ==\ncount: 3\nmean: 2.00\nmin: 2.0\nmax: 2.0'
[ "$OUT2" = "$EXP2" ] || fail "output changed for data2.csv: [$OUT2]"
python3 -c "from statsapp.io import load_rows; assert load_rows('data.csv')==[3.5,40.25,17,9.75,12,1.5]" || fail "io.load_rows wrong"
python3 -c "
from statsapp.pipeline import run_pipeline
lines=run_pipeline([3.5,40.25,17,9.75,12,1.5])
assert lines==['== Report ==','count: 6','mean: 14.00','min: 1.5','max: 40.25'], lines" || fail "pipeline.run_pipeline wrong"
python3 -c "from statsapp.compute import compute_stats; assert compute_stats([1.0,2.0,3.0])=={'count':3,'mean':2.0,'min':1.0,'max':3.0}" || fail "compute_stats missing/changed"
if grep -qE 'print\(|open\(' statsapp/compute.py; then fail "compute.py still has print/open"; fi
if grep -q 'load_and_compute' statsapp/compute.py; then fail "compute.py still defines load_and_compute"; fi
[ -f statsapp/pipeline.py ] || fail "pipeline.py missing"
[ -f statsapp/io.py ] || fail "io.py missing"
echo OK
