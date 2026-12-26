"""The /team editor: adding, changing and removing teammates, going back, input that can't be saved, and the exact
bytes written to team.json. argv: serane binary."""
import os, pathlib, sys, tempfile, time

from terminal_test import Api, Terminal, check, until

ESC, ENTER, CLEAR, CANCEL = "\x1b", "\r", "\x15", "\x03"


def settle(t, quiet=0.3):
    """Waits until nothing has been drawn for a while. A key sent between two questions would go to the prompt."""
    last = start = time.time()
    while time.time() - last < quiet and time.time() - start < 10:
        before = len(t.raw)
        t.pump(0.05)
        if len(t.raw) != before:
            last = time.time()


class Session:
    def __init__(self, tmp, name, team=None, agents=()):
        self.home = pathlib.Path(tmp, name, "home", ".serane")
        ws = pathlib.Path(tmp, name, "ws")
        self.home.mkdir(parents=True)
        ws.mkdir()
        self.file = self.home / "team.json"
        if team is not None:
            self.file.write_text(team)
        bin = pathlib.Path(tmp, name, "bin")
        bin.mkdir()
        for agent in agents:  # found on PATH, so offered; never started
            (bin / agent).write_text("#!/bin/sh\n")
            (bin / agent).chmod(0o755)
        api = Api(["ok"])
        env = {"ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}",
               "PATH": f"{bin}:/usr/bin:/bin"}
        self.t = Terminal(api, str(ws), str(self.home.parent), args=("--no-undo",), env=env)
        until(lambda: b"Ctrl-D quits" in self.t.raw, "the session", pump=self.t.pump)
        settle(self.t)

    def keys(self, *keys):
        """Sends each key, or piece of text, and returns what was drawn after the last."""
        for k in keys:
            self.t.raw = b""
            self.t.send(k)
            settle(self.t)
        return self.t.raw.decode("utf-8", "replace")

    def shows(self, text, *keys):
        drawn = self.keys(*keys)
        check(text in drawn, f"shows {text!r}", drawn)

    def saved(self, expected, what):
        actual = self.file.read_bytes() if self.file.exists() else None
        check(actual == (None if expected is None else expected.encode()), what, repr(actual))

    def close(self):
        self.t.send("\x04")
        until(self.t.exited, "serane to exit", pump=self.t.pump)
        check(os.WIFEXITED(self.t.status) and os.WEXITSTATUS(self.t.status) == 0, "it exits cleanly", str(self.t.status))


ABOUT = "Reviews a finished change for bugs, regressions and missing tests."
HOW = ("Look for real problems: wrong behaviour, broken edge cases, missing tests. Give the file and line of each, and "
       "how it fails. Say so if there are none.")


def role_file(*fields, enabled=True):
    """team.json as the editor writes it, with one role "reviewer"."""
    body = ",\n".join(f'      "{key}": {value}' for key, value in fields)
    tail = ',\n  "enabled": true' if enabled else ""
    return '{\n  "roles": {\n    "reviewer": {\n' + body + "\n    }\n  }" + tail + "\n}\n"


def add_and_change(tmp):
    s = Session(tmp, "add")
    s.shows("Your team", "/team\r")
    # Going back at every step of adding leaves nothing behind.
    s.shows("Add a teammate", ENTER)
    s.shows("Your team", ESC)
    s.shows("What does reviewer run on?", ENTER, "1")
    s.shows("Your team", ESC)
    s.shows("What is it called?", ENTER, "6")
    s.shows("Your team", CANCEL)  # a typed question is left with Ctrl-C
    s.shows("a name needs some letters from a to z", ENTER, "6", "99\r")
    s.shows("What is helper for?", ENTER, "6", "helper\r")
    s.shows("Your team", CANCEL)
    s.shows("May helper change files?", ENTER, "6", "helper\r", "helps\r")
    s.shows("Your team", ESC)
    s.saved(None, "cancelled and refused additions write nothing")

    s.shows("added reviewer, on the lead's model", ENTER, "1", ENTER)
    fields = [("description", f'"{ABOUT}"'), ("instructions", f'"{HOW}"'), ("tools", '["read_file","bash"]')]
    s.saved(role_file(*fields), "a ready-made teammate is saved, and team mode turns on")

    # The overview now has reviewer selected. 4 opens it.
    s.shows("Reasoning effort", "4")
    s.shows("Reasoning effort for reviewer", "2")
    s.keys(ESC)
    s.saved(role_file(*fields), "going back from a change writes nothing")
    s.keys("2", "4")
    fields.append(("effort", '"high"'))
    s.saved(role_file(*fields), "effort is saved")
    s.keys("2", "1")
    fields.pop()
    s.saved(role_file(*fields), "and removed again")

    s.keys("3")
    fields[2] = ("tools", '["read_file","write_file","edit_file","apply_patch","bash","exec"]')
    s.saved(role_file(*fields), "it may change files")

    s.shows("now: ", "4")
    s.keys(ENTER)
    s.saved(role_file(*fields), "an empty answer keeps the description")
    s.keys("4", "Checks.\r")
    fields[0] = ("description", '"Checks."')
    s.saved(role_file(*fields), "a new description is saved")

    s.keys("5", CANCEL)
    s.saved(role_file(*fields), "a cancelled question writes nothing")
    s.keys("5", 'Say "why".\r')
    fields[1] = ("instructions", '"Say \\"why\\"."')
    s.saved(role_file(*fields), "new instructions are saved")

    s.shows("removed reviewer", "6")
    s.saved('{\n  "roles": {},\n  "enabled": true\n}\n', "a removed teammate is gone")
    s.keys("1")
    s.saved('{\n  "roles": {},\n  "enabled": false\n}\n', "team mode turns off")
    s.keys(ESC)
    s.close()


def add_your_own(tmp):
    s = Session(tmp, "own")
    s.shows("Your team", "/team\r")
    s.shows("May second change files?", ENTER, "6", "Second\r", "Gives a second opinion.\r")
    s.shows("What does second run on?", "2")
    s.shows("added second, on the lead's model", "1")
    s.saved('{\n  "roles": {\n    "second": {\n      "description": "Gives a second opinion.",\n'
            '      "tools": ["read_file","write_file","edit_file","apply_patch","bash","exec"]\n'
            '    }\n  },\n  "enabled": true\n}\n', "a teammate of your own that may change files is saved")
    s.keys(ESC)
    s.close()


def pick_an_agent_or_a_model(tmp):
    # Choice 2 is the first thing after the lead's model: an installed agent, else another model.
    for name, agents, on, chosen in (
            ("agent", ("claude-agent-acp",), "", [("agent", '"claude"'), ("edits", "false")]),
            ("model", (), "anthropic", [("provider", '"anthropic"'), ("model", '"first"'), ("tools", '["read_file","bash"]')])):
        s = Session(tmp, name, agents=agents)
        s.shows("Your team", "/team\r")
        s.shows("What does reviewer run on?", ENTER, "1")
        s.shows(f"added reviewer, on {on}", "2")
        s.saved(role_file(("description", f'"{ABOUT}"'), ("instructions", f'"{HOW}"'), *chosen), f"the picked {name} is saved")
        s.keys(ESC)
        s.close()


def keep_and_reset(tmp):
    start = '{"maxParallel":2,"roles":{"worker":{"model":"first"},"other":{"description":"Stays."}}}'
    s = Session(tmp, "keep", start)
    s.shows("Your team", "/team\r")
    s.saved(start, "looking changes nothing")
    s.shows("Put back the defaults", "3")
    s.shows("reset worker", "5")
    s.saved('{\n  "maxParallel": 2,\n  "roles": {\n    "other": {\n      "description": "Stays."\n    }\n  }\n}\n',
            "the worker goes back to its defaults, and the rest is kept")
    s.keys(ESC)
    s.close()


def broken_file(tmp):
    s = Session(tmp, "broken", "{}")
    s.file.write_text("{bad")
    s.shows("error: ~/.serane/team.json", "/team\r")
    s.saved("{bad", "a file that can't be read is left alone")
    s.file.write_text("{}")
    s.shows("Your team", "/team\r")
    s.file.write_text("[]")
    s.shows("not saved: ", "1")
    s.saved("[]", "nor written over when it breaks while the editor is open")
    s.close()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for test in (add_and_change, add_your_own, pick_an_agent_or_a_model, keep_and_reset, broken_file):
            test(tmp)
    print("all team editor tests passed")
