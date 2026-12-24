#!/bin/bash
set -e
if grep -rwq "calc_total" cart.py receipt.py main.py; then echo "old name still present"; exit 1; fi
python3 -c "from cart import compute_total; from receipt import make_receipt" || { echo "import failed"; exit 1; }
OUT=$(python3 main.py)
[ "$OUT" = $'1 x pen\n2 x notebook\nTOTAL: 29.99' ] || { echo "output changed: [$OUT]"; exit 1; }
echo OK
