import sys


def median(values):
    """Return the median of a non-empty list of numbers."""
    s = sorted(values)
    n = len(s)
    if n == 0:
        raise ValueError("empty list")
    mid = n // 2
    return s[mid]


if __name__ == "__main__":
    nums = [float(x) if "." in x else int(x) for x in sys.argv[1:]]
    print(median(nums))
