#!/usr/bin/env python3
"""Check inventory reuse and freshness across calls on one standalone server."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

SERVER = Path(__file__).resolve().parents[1] / 'tools/kt-mcp'


def watches(pid):
    # On Linux, watch descriptor turnover detects an accidental full rewalk
    # without flaky timing thresholds. Other platforms exercise stat fallback.
    try:
        return {line for file in Path(f'/proc/{pid}/fdinfo').glob('*')
                for line in file.read_text().splitlines() if line.startswith('inotify wd:')}
    except OSError:
        return set()


def main():
    with tempfile.TemporaryDirectory(prefix='kt-cache-') as temporary:
        base = Path(temporary)
        project = base / 'project'
        local = project / '.knowledge'
        nested = local / 'nested'
        nested.mkdir(parents=True)
        leaf = nested / 'old.md'
        leaf.write_text('Marker original.\n')
        alias = base / 'alias'
        first, second = base / 'first', base / 'second'
        first.mkdir()
        second.mkdir()
        alias.symlink_to(first)
        config = base / 'config.json'
        config.write_text(json.dumps({'roots': {
            'fixture': {'path': str(local), 'access': 'allow'},
            'alias': {'path': str(alias), 'access': 'allow'},
            'nested': {'path': str(nested), 'access': 'allow'}}}))
        # No sibling CLI, PATH lookup, or inherited actor/session settings.
        binary = shutil.copy(SERVER, base)
        env = dict(HOME=temporary, PATH='', KT_GLOBAL_ROOT=str(base / 'global'),
                   KT_CONFIG=str(config), KT_MCP_CLI=str(base / 'absent'))
        with subprocess.Popen([binary], cwd=project, env=env, text=True,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as server:
            def tool(name, **args):
                request = {'jsonrpc': '2.0', 'id': 1, 'method': 'tools/call',
                           'params': {'name': name, 'arguments': args}}
                server.stdin.write(json.dumps(request) + '\n')
                server.stdin.flush()
                result = json.loads(server.stdout.readline())['result']
                assert not result['isError'], result
                return result['content'][0]['text']

            assert str(first) in tool('roots')
            alias.unlink()
            alias.symlink_to(second)
            roots = tool('roots')
            assert str(second) in roots and str(first) not in roots, roots

            def search(root='local'):
                return tool('grep', root=root, pattern='Marker')

            assert 'original' in search()
            before = watches(server.pid)
            assert 'original' in search()
            if before:
                assert watches(server.pid) == before, 'unchanged inventory was rebuilt'
            assert 'original' in search('nested')
            leaf.write_text('Marker updated in place.\n')
            assert 'updated in place' in search()
            new = nested / 'branch' / 'new.md'
            new.parent.mkdir()
            new.write_text('Marker addition.\n')
            for root in ('local', 'nested'):
                assert 'addition' in search(root)
            leaf.unlink()
            new.rename(nested / 'moved.md')
            for root in ('nested', 'local'):
                text = search(root)
                assert 'moved.md' in text and 'old.md' not in text and 'new.md' not in text, text
            server.stdin.close()
            assert server.wait(timeout=5) == 0
    print('standalone MCP root resolution and inventory checks passed')


if __name__ == '__main__':
    main()
