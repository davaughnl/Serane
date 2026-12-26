"""Command discovery and dispatch without a real provider, server, or agent."""
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from terminal_test import SERANE, Api, check

with TemporaryDirectory() as directory:
    root = Path(directory)
    home = root / 'home'
    home.mkdir()
    work = root / 'work'
    work.mkdir()
    api = Api(['mock reply'])
    env = {'PATH': '/usr/bin:/bin', 'HOME': str(home), 'SERANE_UPDATE_CHECK': 'off',
           'ANTHROPIC_API_KEY': 'test', 'ANTHROPIC_BASE_URL': f'http://127.0.0.1:{api.server.server_port}'}

    def run(*args, lines=''):
        return subprocess.run([SERANE, *args], cwd=work, env=env, input=lines,
                              capture_output=True, text=True, timeout=10)

    commands = ('ask', 'ssh', 'login', 'logout', 'models', 'undo', 'redo', 'restore', 'acp', 'agents',
                'sessions', 'rename', 'usage', 'plugin', 'team', 'mcp', 'doctor')
    top = run('--help').stdout
    for name in commands:
        p = run(name, '--help')
        check(p.returncode == 0 and p.stdout.startswith('usage: serane ' + name) and not p.stderr,
              name + ' has its own help', p.stdout + p.stderr)
        check('  serane ' + name in top, name + ' is listed in main help', top)
    p = run('mcp', 'call', '--help')
    check(p.returncode == 0 and 'usage: serane mcp call' in p.stdout, 'MCP tool call has its own help', p.stderr)
    check(not (home / '.serane').exists(), 'help does not initialize a session')

    for args in [('agents', 'extra'), ('mcp', 'extra'), ('acp', 'extra'), ('team', 'extra'), ('usage', 'extra'),
                 ('rename', 'id'), ('sessions', 'show')]:
        p = run(*args)
        check(p.returncode == 2 and p.stderr.startswith('serane:'), 'reject extra or missing arguments: ' + str(args), p.stderr)
    for bare, explicit in [('sessions', ('sessions', 'list')), ('mcp', ('mcp', 'list')),
                           ('plugin', ('plugin', 'list')), ('team', ('team', 'list'))]:
        check(run(bare).stdout == run(*explicit).stdout, bare + ' and explicit list agree')
    p = run('plugin', 'remove', '--', '-not-installed')
    check(p.returncode == 1, 'plugin arguments after -- are passed literally', p.stdout + p.stderr)

    p = run('--no-mcp', '--no-plugins', '--no-save', '--no-undo', lines='\n'.join((
        '/help', '/history --all', '/history all', '/mcp list', '/permissions list', '/stop 12oops',
        '/update extra', '/team extra', '/detach extra', '/quit extra', '/exit', '')))
    out = p.stdout + p.stderr
    for expected in ['Session commands:', '/model [', '/team [on|off]', '/history [--all]', '/exit',
                     'no saved conversations', 'no MCP servers', 'nothing is allowed', 'usage: /stop <id>',
                     'usage: /update', 'usage: /team', 'usage: /detach', 'usage: /exit']:
        check(expected in out, 'native session: ' + expected, out)
    check(out.count('\n  /model [') == 1 and out.count('\n  /team [') == 1, 'no duplicate help rows', out)
    check(not api.bodies, 'known local commands with bad arguments never become model prompts', out)

    log = root / 'agent.jsonl'
    (home / '.serane' / 'agents.json').write_text(json.dumps({'agents': {'fixture': {
        'command': sys.executable, 'args': [str(Path(__file__).with_name('mock_team_agent.py').resolve()), str(log)]}}}))
    p = run('--no-mcp', '--no-plugins', '-a', 'fixture', 'usage', 'DO:[["say","from ACP"]]')
    check(p.returncode == 0 and 'from ACP' in p.stdout, 'a command-shaped prompt still reaches -a', p.stdout + p.stderr)
    p = run('--no-mcp', '--no-plugins', '-a', 'fixture', lines='/help\n/model\tbig\n/model too many\n/help extra\n/quit extra\n/quit\n')
    out = p.stdout + p.stderr
    check(p.returncode == 0 and 'Serane commands' in out and 'usage: /model [<id>]' in out and 'usage: /help' in out and
          'usage: /exit' in out, 'ACP client explains bad local input', out)
    rows = [json.loads(row) for row in log.read_text().splitlines()]
    check(sum('prompt' in row for row in rows) == 1 and any(row.get('option') == ['m', 'big'] for row in rows),
          'ACP local commands stay local and tabs work', str(rows))
