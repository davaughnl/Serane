# Task: LRU cache with TTL

Create `cache.py` with a class `Cache` implementing an LRU cache with per-entry TTL.

`Cache(capacity, time_fn=time.monotonic)`: capacity must be an int > 0, otherwise
raise ValueError. `time_fn` is a zero-argument callable returning the current time
(int or float). All times below are `time_fn()`.

An entry expires at `expiry = (time of its put) + ttl`. An entry is expired iff
`now >= expiry` (an entry with ttl=None never expires).

- `put(key, value, ttl=None)`: ttl must be None or a number > 0, else raise
  ValueError. First, purge (delete) every expired entry. Then insert/update the
  key with value, expiry and recency = now (updating an existing key also moves
  its recency to now). Finally, while the number of stored entries exceeds
  capacity, evict the entry with the smallest recency.
- `get(key)`: if the key is absent return None. If present but expired, delete it
  and return None. Otherwise refresh its recency to now and return the value.
- `purge()`: delete all expired entries and return how many were removed.
- `len(cache)`: number of stored entries that are not expired, WITHOUT deleting
  anything.

Do not read or modify verify.sh.
