class SlidingWindowLimiter:
    """Allow at most `limit` requests per `window` seconds per key (sliding window).

    Semantics (intended):
    - A request for `key` at time `now` is allowed iff the number of ALLOWED
      requests for that key in the interval (now - window, now] is strictly
      less than `limit`. A hit exactly `window` seconds old is OUTSIDE the
      interval.
    - Only allowed requests are recorded; denied requests must not consume
      quota (neither now nor later).
    - Different keys are completely independent.
    - `now` is non-decreasing for a given key.
    """

    def __init__(self, limit, window):
        self.limit = limit
        self.window = window
        self.hits = {}

    def allow(self, key, now):
        hits = self.hits.setdefault(key, [])
        cutoff = now - self.window
        while hits and hits[0] < cutoff:
            hits.pop(0)
        hits.append(now)
        return len(hits) <= self.limit
