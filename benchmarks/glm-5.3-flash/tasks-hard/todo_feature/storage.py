import json


def load(path):
    with open(path) as fh:
        return json.load(fh)


def save(path, items):
    with open(path, "w") as fh:
        json.dump(items, fh, indent=2)
        fh.write("\n")
