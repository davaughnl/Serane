"""Commands get the login shell's environment in every mode. argv: serane binary."""
import os

import cli_test as fixture
import plugin_test as helper

check, put, home, serane = fixture.check, helper.put, helper.home, helper.serane


def tool(folder, says):
    put(home(folder, "mytool"), f'#!/bin/sh\necho "{says} $LOGIN_VAR $KEPT [$OPENAI_API_KEY]"\n')
    home(folder, "mytool").chmod(0o755)


def run(*commands, profile):
    put(home(".bash_profile"), profile)
    script = [[["bash", {"command": c}]] for c in commands] + ["done"]
    code, out, api = serane("-y", "go", script=script,
                            env={"PATH": "/usr/bin:/bin", "SHELL": "/bin/bash", "KEPT": "ours"})
    check(code == 0, "it ran", out)
    return [r["content"] for r in api.results()]


def test_commands():
    tool("tools", "first")
    tool("tools2", "second")
    count = home("count")
    setup = (f'echo x >> "{count}"\nexport PATH="$HOME/tools:$PATH" LOGIN_VAR=yes KEPT=shell OPENAI_API_KEY=sk-from-profile\n')
    change = """sed -i.bak 's/tools:/tools2:/; s/LOGIN_VAR=yes/LOGIN_VAR=again/' "$HOME/.bash_profile" """
    first, second, _, third = run("mytool", "mytool", change, "mytool", profile=setup)
    check("first yes ours []" in first, "the login PATH and variables, keeping ours and no provider key", first)
    check("first yes ours" in second, "the same again", second)
    check("second again ours" in third, "a changed startup file is read again", third)
    # One shell per version of the startup files: interactive bash reads .bash_profile once.
    check(len(count.read_text().split()) == 2, "captured once, then once more after the change", count.read_text())
    left = [p for p in home(".serane").rglob("*") if p.is_file() and b"sk-from-profile" in p.read_bytes()]
    check(not left, "never written to disk", str(left))


def test_nothing_until_a_command():
    put(home(".bash_profile"), f'echo x >> "{home("count")}"\n')
    code, out, _ = serane("go", env={"SHELL": "/bin/bash"})
    check(code == 0 and not home("count").exists(), "a session with no command starts no shell", out)


if __name__ == "__main__":
    helper.run_tests(test_commands, test_nothing_until_a_command)
    print("all login environment tests passed")
