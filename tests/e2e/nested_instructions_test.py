"""A folder's AGENTS.md loads when a search has hits in it or a command names a file in it. argv: serane binary."""
import cli_test as fixture
import plugin_test as helper

check, put, ws, serane = fixture.check, helper.put, helper.ws, helper.serane


def results(*calls):
    put(ws("AGENTS.md"), "ROOT RULES")
    put(ws("hit", "AGENTS.md"), "HIT RULES")
    put(ws("hit", "a.txt"), "needle\n")
    put(ws("other", "AGENTS.md"), "OTHER RULES")
    put(ws("other", "b.txt"), "hay\n")
    code, out, api = serane("-y", "go", script=[[list(c)] for c in calls] + ["done"])
    check(code == 0, "it ran", out)
    return [r["content"] for r in api.results()]


def test_search():
    first, again, files = results(("search", {"query": "needle"}), ("search", {"query": "needle"}),
                                  ("search", {"mode": "files", "query": "b.txt"}))
    check("HIT RULES" in first and "OTHER RULES" not in first, "a hit's folder", first)
    check("HIT RULES" not in again, "once", again)
    check("OTHER RULES" not in files, "a list of names isn't work in the folder", files)


def test_bash():
    names_none, named = results(("bash", {"command": "echo other nothing.txt"}), ("bash", {"command": "cat 'other/b.txt'; false"}))
    check("RULES" not in names_none.replace("ROOT", ""), "no file named", names_none)
    check("OTHER RULES" in named and "HIT RULES" not in named, "a named file's folder, even if the command fails", named)
    after_cd, after_subshell = results(("bash", {"command": "cd hit && cat a.txt"}),
                                       ("bash", {"command": "(cd hit); cat other/b.txt"}))
    check("HIT RULES" in after_cd, "a file named after a cd", after_cd)
    check("OTHER RULES" in after_subshell, "a subshell's cd doesn't hide a file named after it", after_subshell)


if __name__ == "__main__":
    helper.run_tests(test_search, test_bash)
    print("all nested instructions tests passed")
