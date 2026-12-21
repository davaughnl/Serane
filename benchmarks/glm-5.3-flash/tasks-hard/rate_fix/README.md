# Task: fix the sliding-window rate limiter

`limiter.py` in the current directory documents the intended semantics in its
docstring, but the implementation is buggy. Fix the implementation so that the
documented semantics hold exactly. Do not change the class name, the method
names, or their signatures.

Intended semantics (must hold exactly):
- `allow(key, now)` returns True iff the number of previously ALLOWED requests
  for `key` inside the interval (now - window, now] is strictly less than
  `limit`. A hit exactly `window` seconds old is OUTSIDE the interval.
- Only allowed requests are recorded. A denied request must not consume quota
  (now or later).
- Different keys are completely independent.
- `now` is non-decreasing for a given key.

Do not read or modify verify.sh.
