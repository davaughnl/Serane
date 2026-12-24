import sys

from storage import load, save


def next_id(items):
    return max((it["id"] for it in items), default=0) + 1


def main(argv):
    if len(argv) < 2:
        print("usage: todo.py <command> [args]")
        return 2
    cmd = argv[1]
    items = load("todo.json")
    if cmd == "list":
        for it in items:
            print("%d [%s] %s" % (it["id"], "x" if it["done"] else " ", it["title"]))
        return 0
    if cmd == "add":
        title = argv[2]
        item = {"id": next_id(items), "title": title, "done": False}
        items.append(item)
        save("todo.json", items)
        print("added %d" % item["id"])
        return 0
    if cmd == "done":
        nid = int(argv[2])
        for it in items:
            if it["id"] == nid:
                it["done"] = True
        save("todo.json", items)
        return 0
    print("unknown command: %s" % cmd)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
