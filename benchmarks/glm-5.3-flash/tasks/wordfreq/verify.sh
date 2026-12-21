#!/bin/bash
set -e
OUT=$(printf 'The cat and the Cat sat on the mat. The MAT!' | python3 wordfreq.py 2>&1)
[ "$OUT" = $'the 4\ncat 2\nmat 2' ] || { echo "MISMATCH basic: got [$OUT]"; exit 1; }
OUT2=$(printf 'alpha beta gamma' | python3 wordfreq.py 2>&1)
[ "$OUT2" = $'alpha 1\nbeta 1\ngamma 1' ] || { echo "MISMATCH tie order: got [$OUT2]"; exit 1; }
OUT3=$(printf 'Hello hello HELLO world' | python3 wordfreq.py 2>&1)
[ "$OUT3" = $'hello 3\nworld 1' ] || { echo "MISMATCH small: got [$OUT3]"; exit 1; }
echo OK
