def compute_stats(numbers):
    return {
        "count": len(numbers),
        "mean": sum(numbers) / len(numbers),
        "min": min(numbers),
        "max": max(numbers),
    }


def load_and_compute(path):
    # mixed concerns: file I/O + computation + printing
    with open(path) as fh:
        rows = [float(line.strip()) for line in fh if line.strip()]
    print("loaded", len(rows), "rows")
    stats = compute_stats(rows)
    print("computed", stats["count"], "stats")
    return stats
