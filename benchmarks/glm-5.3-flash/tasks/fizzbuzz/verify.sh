#!/bin/bash
set -e
[ "$(python3 fizzbuzz.py 5)" = $'1\n2\nFizz\n4\nBuzz' ] || { echo "N=5 failed"; exit 1; }
[ "$(python3 fizzbuzz.py 15 | tail -1)" = "FizzBuzz" ] || { echo "N=15 last failed"; exit 1; }
[ "$(python3 fizzbuzz.py 15 | sed -n '3p;5p;15p')" = $'Fizz\nBuzz\nFizzBuzz' ] || { echo "N=15 lines failed"; exit 1; }
[ "$(python3 fizzbuzz.py 16 | tail -1)" = "16" ] || { echo "N=16 last failed"; exit 1; }
echo OK
