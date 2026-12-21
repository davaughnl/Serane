def format_report(stats):
    return [
        "== Report ==",
        "count: %d" % stats["count"],
        "mean: %.2f" % stats["mean"],
        "min: %s" % stats["min"],
        "max: %s" % stats["max"],
    ]
