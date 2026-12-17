"""Interactive defaults persist per provider and explicit startup options win."""
import json
import os
import subprocess
import sys
import tempfile

binary = os.path.abspath(sys.argv[1])
with tempfile.TemporaryDirectory() as home:
    env = {"HOME": home, "PATH": os.environ["PATH"], "ANTHROPIC_API_KEY": "test",
           "OPENAI_API_KEY": "test", "PIKACHU_CACHE_WARMING": "off"}

    def run(commands, *args, extra_env=None):
        result = subprocess.run([binary, "--plain", "--no-mcp", *args], input=commands + "\n/exit\n",
                                text=True, capture_output=True, env={**env, **(extra_env or {})}, timeout=15)
        assert result.returncode == 0, result.stderr
        return result.stdout

    run("/model custom-model\n/effort medium", "-p", "anthropic", "--no-save")
    output = run("/effort", "-p", "anthropic")
    assert "anthropic · custom-model" in output and "reasoning: medium" in output
    output = run("/effort", "-p", "anthropic", "-m", "override", "-e", "low")
    assert "anthropic · override" in output and "reasoning: low" in output
    output = run("/effort", "-p", "anthropic", extra_env={"PIKACHU_MODEL": "env-model"})
    assert "anthropic · env-model" in output and "reasoning: medium" in output
    output = run("/effort", "-p", "openai")
    assert "custom-model" not in output and "reasoning: medium" not in output
    run("/model other-model", "-p", "openai")
    with open(os.path.join(home, ".pikachu", "defaults.json")) as f:
        saved = json.load(f)
    assert saved["anthropic"] == {"model": "custom-model", "effort": "medium"}
    assert saved["openai"]["model"] == "other-model"
