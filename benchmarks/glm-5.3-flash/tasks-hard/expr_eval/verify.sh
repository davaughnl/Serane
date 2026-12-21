#!/bin/bash
set -e
fail() { echo "FAIL: $1"; exit 1; }
check() {
  local e="$1" exp="$2" got rc=0
  got=$(python3 expr.py "$e" 2>/dev/null) || rc=$?
  [ $rc -eq 0 ] || fail "[$e] expected exit 0, got $rc"
  [ "$got" = "$exp" ] || fail "[$e] expected [$exp] got [$got]"
}
checkerr() {
  local e="$1" kind="$2" out err rc=0
  out=$(python3 expr.py "$e" 2>/tmp/exprerr.txt) || rc=$?
  [ $rc -eq 2 ] || fail "[$e] expected exit 2, got $rc"
  [ -z "$out" ] || fail "[$e] expected empty stdout, got [$out]"
  err=$(cat /tmp/exprerr.txt)
  [ "$err" = "error: $kind" ] || fail "[$e] expected stderr [error: $kind] got [$err]"
}
check '1+2*3' $'1\n2\n3\n*\n+\n= 7'
check '1 + 2' $'1\n2\n+\n= 3'
check '(1+2)*3' $'1\n2\n+\n3\n*\n= 9'
check '10/3' $'10\n3\n/\n= 3'
check '10%3' $'10\n3\n%\n= 1'
check '7-2-1' $'7\n2\n-\n1\n-\n= 4'
check '2*-3' $'2\n3\nneg\n*\n= -6'
check '-5' $'5\nneg\n= -5'
check '-(2+3)*4' $'2\n3\n+\nneg\n4\n*\n= -20'
check '100/(2+3)' $'100\n2\n3\n+\n/\n= 20'
check '10/(-3)' $'10\n3\nneg\n/\n= -3'
check '10%(-3)' $'10\n3\nneg\n%\n= 1'
check '(-7)/2' $'7\nneg\n2\n/\n= -3'
check '(1+2)*(3+4)' $'1\n2\n+\n3\n4\n+\n*\n= 21'
check '999999999999+1' $'999999999999\n1\n+\n= 1000000000000'
checkerr '100/(2-2)' 'division by zero'
checkerr '9%0' 'division by zero'
checkerr '1+' 'syntax'
checkerr '(1+2' 'syntax'
checkerr '1&2' 'syntax'
checkerr 'x+1' 'undefined variable x'
checkerr '12 3' 'syntax'
checkerr '' 'syntax'
echo OK
