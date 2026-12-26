"""Interactive defaults persist per provider and explicit startup options win."""
import json, os, subprocess, sys, tempfile

binary = os.path.abspath(sys.argv[1])


def session(env, commands, *args):
    """What an interactive session prints when given `commands` and then /exit."""
    result = subprocess.run([binary, "--no-mcp", *args], input=commands + "\n/exit\n", text=True, capture_output=True, env=env, timeout=15)
    assert result.returncode == 0, result.stderr
    return result.stdout


with tempfile.TemporaryDirectory() as home:
    env = {"HOME": home, "PATH": os.environ["PATH"], "ANTHROPIC_API_KEY": "test", "OPENAI_API_KEY": "test", "SERANE_CACHE_WARMING": "off"}
    session(env, "/model custom-model\n/effort medium", "-s", "anthropic", "--no-save")
    # Startup options and variables, and what /effort then shows of the model and effort.
    for args, extra, model, effort in (((), {}, "custom-model", "medium"),
                                       (("-m", "override", "-e", "low"), {}, "override", "low"),
                                       ((), {"SERANE_MODEL": "env-model"}, "env-model", "medium")):
        output = session({**env, **extra}, "/effort", "-s", "anthropic", *args)
        assert f"anthropic · {model}" in output and f"reasoning: {effort}" in output, output
    output = session(env, "/effort", "-s", "openai")
    assert "custom-model" not in output and "reasoning: medium" not in output, output
    session(env, "/model other-model", "-s", "openai")
    with open(os.path.join(home, ".serane", "defaults.json")) as f:
        saved = json.load(f)
    assert saved["anthropic"] == {"model": "custom-model", "effort": "medium"}
    assert saved["openai"]["model"] == "other-model"
