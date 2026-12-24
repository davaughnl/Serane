# Task: CSV to JSON

Create `convert.py` in the current directory that:
1. Reads `data.csv` (same directory; header: id,name,qty,price).
2. Writes `data.json` (same directory): a JSON array with one object per data row,
   in the same row order, each object with keys id, name, qty, price.
3. `id` and `qty` must be JSON numbers, `price` a JSON number, `name` a string.
4. Pretty-prints the JSON with indent=2.

Do not change data.csv. Do not read or modify verify.sh.
