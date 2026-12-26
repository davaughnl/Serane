"""Agent Skills from the user's and the project's skills folders. argv: serane binary."""
import pathlib

import cli_test as fixture
import plugin_test as helper

check, put, home, ws, serane = fixture.check, helper.put, helper.home, helper.ws, helper.serane


def skill(folder, name, description):
    put(folder / name / "SKILL.md", f"---\nname: {name}\ndescription: {description}\n---\nBODY OF {name}.")


def sent(api):
    return str(api.bodies[0]["messages"]) if api.bodies else ""


def test_user_skills():
    skill(home(".serane", "skills"), "release-notes", "Writes release notes")
    skill(home(".agents", "skills"), "triage", "Sorts bug reports")
    skill(home(".agents", "skills"), "release-notes", "SHADOWED")
    put(home(".agents", "skills", "broken", "SKILL.md"), "---\nname: broken\n---\nno description")
    path = str(home(".serane", "skills", "release-notes", "SKILL.md").resolve())
    code, out, api = serane("go", script=[[["read_file", {"path": path}]], "done"])
    first = sent(api)
    check(code == 0 and "Writes release notes" in first and "Sorts bug reports" in first, "both folders are listed", out + first)
    check("SHADOWED" not in first and "BODY OF" not in first, "one of a name, and no bodies", first)
    check("BODY OF release-notes" in api.results()[0]["content"], "the body is read on demand without asking", out)
    check("broken" in out and "needs a description" in out, "a bad skill is reported", out)
    code, out, api = serane("--no-plugins", "go")
    check("Writes release notes" in sent(api), "skills aren't plugins", sent(api))


def test_project_skills():
    skill(ws(".serane", "skills"), "deploy", "Deploys this project")
    skill(ws(".agents", "skills"), "lint", "Lints this project")
    put(pathlib.Path(fixture.work, "outside", "SKILL.md"), "---\nname: stolen\ndescription: OUTSIDE\n---\n")
    ws(".agents", "skills", "stolen").symlink_to(pathlib.Path(fixture.work, "outside"))
    code, out, api = serane("go")
    check(code == 0 and "Deploys this project" not in sent(api) and "not trusted yet" in out, "not listed unasked", out)
    out, api = helper.on_terminal([("Trust this folder's skills? [y/N]", "n"), ("› ", "/exit")])
    check("skill deploy" in out and "skill lint" in out, "the question names them", out)
    check(not home(".serane", "trusted").exists(), "a no isn't remembered")
    out, api = helper.on_terminal([("Trust this folder's skills? [y/N]", "y"), ("› ", "/skills"), ("skill lint", "hello"),
                                   ("done", "/exit")])
    check("skill deploy: Deploys this project" in out and "Deploys this project" in sent(api) and "OUTSIDE" not in sent(api),
          "once trusted they are listed, but not one that links out", out)
    code, out, api = serane("go")
    check("Lints this project" in sent(api), "the trust is remembered", out)
    lines = home(".serane", "trusted").read_text().splitlines()
    check(len(lines) == 1 and lines[0].startswith("skills:") and lines[0].endswith(" " + fixture.ws), "it trusts only the skills")
    for change in (("added", "Added by a pull"), ("lint", "Lints differently")):
        skill(ws(".agents", "skills"), *change)
        code, out, api = serane("go")
        check("Deploys this project" not in sent(api) and "changed since" in out, f"asks again after {change[0]}", out)
    helper.on_terminal([("Trust this folder's skills? [y/N]", "y"), ("› ", "/exit")])
    put(ws(".mcp.json"), '{"mcpServers": {"x": {"command": "true"}}}')
    code, out, api = serane("go")
    check("not trusted yet" in out, "trusting skills doesn't trust MCP servers", out)
    put(home(".serane", "trusted"), fixture.ws + "\n")
    code, out, api = serane("go")
    check("Lints this project" not in sent(api), "trusting MCP servers doesn't trust skills", out)


def test_no_skills():
    out, _ = helper.on_terminal([("› ", "/skills"), ("no skills", "/exit")])
    check("no skills (add <name>/SKILL.md" in out, "/skills says where to put them", out)


def test_acp():
    """`serane acp` lists the user's skills, and the project's only in a trusted folder."""
    skill(home(".agents", "skills"), "triage", "Sorts bug reports")
    skill(ws(".agents", "skills"), "lint", "Lints this project")
    for trusted in (False, True):
        if trusted:
            helper.on_terminal([("Trust this folder's skills? [y/N]", "y"), ("› ", "/exit")])
        api = fixture.Api(["done"])
        agent = fixture.Acp(api.env)
        agent.call(1, "initialize", {"protocolVersion": 1})
        agent.prompt(agent.new_session())
        agent.p.stdin.close()
        agent.p.wait(timeout=10)
        check("Sorts bug reports" in sent(api) and ("Lints this project" in sent(api)) == trusted,
              f"acp, folder trusted: {trusted}", sent(api))


if __name__ == "__main__":
    helper.run_tests(test_user_skills, test_project_skills, test_no_skills, test_acp)
    print("all skills tests passed")
