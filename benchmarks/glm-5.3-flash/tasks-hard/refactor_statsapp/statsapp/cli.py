import sys

from statsapp.compute import load_and_compute
from statsapp.report import format_report


def main(argv):
    if len(argv) != 2:
        print("usage: python3 -m statsapp <data.csv>")
        return 2
    stats = load_and_compute(argv[1])
    for line in format_report(stats):
        print(line)
    return 0
