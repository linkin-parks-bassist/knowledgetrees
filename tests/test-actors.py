#!/usr/bin/env python3
"""Actor authority follows a trusted launcher, never the containing project."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

CLI = Path(__file__).resolve().parents[1] / 'tools/kt'
SERVER = CLI.with_name('kt-mcp')


def main():
    with tempfile.TemporaryDirectory(prefix='kt-actors-') as temporary:
        base = Path(temporary)
        projects = [base / 'one', base / 'two']
        vault = base / 'vault'
        for path in projects:
            (path / '.knowledge').mkdir(parents=True)
        vault.mkdir()
        (vault / 'answer.md').write_text('Actor fixture knowledge.\n')
        config = base / 'roots.json'
        original = {'roots': {'vault': {'path': str(vault), 'access': 'ask'}}, 'projects': {}}
        config.write_text(json.dumps(original))
        env = {**os.environ, 'KT_CONFIG': str(config), 'KT_GLOBAL_ROOT': str(base / 'global'),
               'KT_MCP_CLI': str(CLI), 'KT_ACCESS_STATE_DIR': str(base / 'state')}
        for key in ('KT_ACTOR', 'KT_SESSION_ID', 'COINTOS_OPENCODE_SESSION',
                    'CODEX_THREAD_ID', 'OPENCODE_SESSION_ID'):
            env.pop(key, None)

        def command(*args, actor=None, cwd=projects[0], expected=0):
            selected = {**env, **({'KT_ACTOR': actor} if actor is not None else {})}
            result = subprocess.run([str(CLI), *args], cwd=cwd, env=selected,
                                    text=True, capture_output=True, timeout=10)
            assert result.returncode == expected, (args, result.stdout, result.stderr)
            return result.stdout + result.stderr

        command('open', 'vault:answer.md', expected=3)
        command('actor', 'coin', 'allow', expected=3)
        assert json.loads(config.read_text()) == original
        assert '[y/N]' not in command('actor', 'coin', 'allow', '--confirm')
        granted = json.loads(config.read_text())
        assert granted['projects'] == original['projects'] and granted['roots'] == original['roots']
        for project in projects:
            assert 'Actor fixture' in command('open', 'vault:answer.md', actor='coin', cwd=project)
            assert 'actor grant (coin)' in command('grants', actor='coin', cwd=project)
            command('open', 'vault:answer.md', cwd=project, expected=3)
            command('open', 'vault:answer.md', actor='another-bot', cwd=project, expected=3)
        # New registrations automatically participate, without rewriting the actor grant.
        fresh = base / 'fresh'; fresh.mkdir(); (fresh / 'answer.md').write_text('Fresh actor fixture.\n')
        current = json.loads(config.read_text()); current['roots']['fresh'] = {'path': str(fresh), 'access': 'ask'}
        config.write_text(json.dumps(current))
        assert 'Fresh actor' in command('open', 'fresh:answer.md', actor='coin')
        command('open', 'fresh:answer.md', expected=3)
        # An explicit authorized path need not be registered. Its nested
        # private root must still be excluded from every inventory scan.
        explicit = base / 'specimen'
        nested = explicit / 'restricted'
        nested.mkdir(parents=True)
        (explicit / 'visible.md').write_text('fixtureword ' * 501)
        (nested / 'hidden.md').write_text('fixtureword ' * 600)
        current['roots']['restricted'] = {'path': str(nested), 'access': 'force-private'}
        config.write_text(json.dumps(current))
        for args in [('audit',), ('find', 'fixtureword'), ('grep', 'fixtureword')]:
            report = command(*args, '--root', str(explicit), actor='coin')
            assert 'visible.md' in report and 'hidden.md' not in report, report
            if args == ('audit',):
                assert 'words=501' in report and 'scanned=1 ' in report
        command('audit', '--root', str(explicit), actor='another-bot', expected=3)
        outside = base / 'other project' / '.knowledge'
        plan = outside / 'what/is/the/plan.md'
        plan.parent.mkdir(parents=True)
        plan.write_text('Scoped plan.\n\n![[detail.md]]\n')
        (outside / 'detail.md').write_text('Scoped detail.\n')
        address = f'{outside}:what/is/the/plan.md'
        assert 'Scoped detail.' in command('open', address, actor='coin')
        command('open', address, actor='another-bot', expected=3)
        command('open', f'{explicit}:restricted/hidden.md', actor='coin', expected=3)
        command('open', f'{outside}:../../vault/answer.md', actor='coin', expected=2)
        digest = hashlib.sha256(plan.read_bytes()).hexdigest()
        command('rewrite', address, digest, plan.read_text(), '--dry-run', actor='coin')
        command('rewrite', address, digest, 'Denied', actor='another-bot', expected=3)
        hidden = nested / 'hidden.md'
        command('rewrite', f'{explicit}:restricted/hidden.md', hashlib.sha256(hidden.read_bytes()).hexdigest(),
                'Denied', actor='coin', expected=3)
        link = base / 'link'
        link.symlink_to(outside, target_is_directory=True)
        assert 'symlink' in command('rewrite', f'{link}:what/is/the/plan.md', digest,
                                    'Rejected', actor='coin', expected=2)
        assert hashlib.sha256(plan.read_bytes()).hexdigest() == digest
        # Ordinary root denial and forced privacy remain stronger than actor authority.
        for policy in ('deny', 'force-private'):
            current['roots']['vault']['access'] = policy; config.write_text(json.dumps(current))
            output = command('open', 'vault:answer.md', actor='coin', expected=3)
            assert 'Actor fixture knowledge' not in output
        current['roots']['vault']['access'] = 'ask'; config.write_text(json.dumps(current))
        # The actual MCP subprocess inherits identity; its claimed client name grants nothing.
        def mcp(actor):
            selected = {**env, **({'KT_ACTOR': actor} if actor else {})}
            with subprocess.Popen([str(SERVER)], cwd=projects[0], env=selected,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as server:
                def rpc(ident, method, params):
                    server.stdin.write(json.dumps({'jsonrpc': '2.0', 'id': ident, 'method': method, 'params': params})+'\n'); server.stdin.flush()
                    return json.loads(server.stdout.readline())
                rpc(1, 'initialize', {'clientInfo': {'name': 'coin', 'version': '1'}, 'capabilities': {}})
                if actor:
                    before = config.read_bytes()
                    for i, (name, arguments) in enumerate([
                        ('lookup', {'root': str(outside), 'question': 'what is the plan'}),
                        ('read', {'address': address}),
                    ], 20):
                        result = rpc(i, 'tools/call', {'name': name, 'arguments': arguments})['result']
                        assert not result['isError'] and 'Scoped detail.' in str(result), result
                        assert result['structuredContent']['source'] == plan.read_text()
                    read = result['structuredContent']
                    edit = dict(address=read['address'], revision=read['revision'], answer=read['source'])
                    original = plan.read_bytes()
                    preview = rpc(30, 'tools/call', {'name': 'rewrite', 'arguments': dict(edit, dry_run=True)})['result']
                    assert not preview['isError'] and 'No change' in str(preview), preview
                    assert plan.read_bytes() == original and config.read_bytes() == before
                    changed = dict(edit, answer=edit['answer'].replace('Scoped plan.', 'Updated plan.'))
                    committed = rpc(31, 'tools/call', {'name': 'rewrite', 'arguments': changed})['result']
                    assert not committed['isError'] and 'Updated plan.' in plan.read_text(), committed
                    stale = rpc(32, 'tools/call', {'name': 'rewrite', 'arguments': edit})['result']
                    assert stale['isError'] and 'stale' in str(stale), stale
                    reread = rpc(33, 'tools/call', {'name': 'read', 'arguments': {'address': address}})['result']
                    assert reread['structuredContent']['source'] == changed['answer']
                    assert 'Scoped detail.' in str(reread)
                    roots = rpc(22, 'tools/call', {'name': 'roots', 'arguments': {}})
                    assert str(outside) not in str(roots) and config.read_bytes() == before
                    blocked = rpc(23, 'tools/call', {'name': 'read', 'arguments': {
                        'address': f'{explicit}:restricted/hidden.md'}})['result']
                    assert blocked['isError'] and 'fixtureword' not in str(blocked)
                    limited = json.loads(before)
                    limited['actors'][actor] = {'default': 'allow', 'roots': {str(outside): 'deny'}}
                    config.write_text(json.dumps(limited))
                    denied = rpc(24, 'tools/call', {'name': 'read', 'arguments': {
                        'address': address}})['result']
                    assert denied['isError'] and 'Scoped detail.' not in str(denied), denied
                    denied_edit = dict(edit, revision=reread['structuredContent']['revision'])
                    refused = rpc(34, 'tools/call', {'name': 'rewrite', 'arguments': denied_edit})['result']
                    assert refused['isError'] and 'Updated plan.' in plan.read_text(), refused
                    config.write_bytes(before)
                    tree = projects[1] / '.knowledge'
                    args = {'root': str(tree), 'question': 'what is first use', 'answer': 'First-call fixture.'}
                    before = config.read_bytes()
                    status = rpc(10, 'tools/call', {'name': 'access_status', 'arguments': {'root': str(tree)}})
                    assert 'actor grant' in str(status), status
                    leaf = tree / 'what/is/first/use.md'
                    preview = rpc(11, 'tools/call', {'name': 'add', 'arguments': dict(args, dry_run=True)})['result']
                    assert not preview['isError'] and 'Would create' in str(preview), preview
                    assert not leaf.exists() and config.read_bytes() == before
                    added = rpc(12, 'tools/call', {'name': 'add', 'arguments': args})['result']
                    assert not added['isError'] and 'First-call fixture.' in leaf.read_text(), added
                    read = rpc(13, 'tools/call', {'name': 'read', 'arguments': {
                        'address': f'{tree}:what/is/first/use.md'}})['result']
                    assert not read['isError'] and 'First-call fixture.' in str(read), read
                    assert [entry['access'] for entry in json.loads(config.read_text())['roots'].values()
                            if entry['path'] == str(tree)] == ['ask']
                result = rpc(2, 'tools/call', {'name': 'read', 'arguments': {'address': 'vault:answer.md'}})
                server.stdin.close(); server.wait(timeout=10)
                return json.dumps(result)
        assert 'Actor fixture knowledge' in mcp('coin')
        assert 'Actor fixture knowledge' not in mcp(None)
        # A legacy directory grant must not follow an agent into a checkout.
        tree = projects[0] / '.knowledge'
        (tree / 'private.md').write_text('Private checkout answer.')
        current = json.loads(config.read_text())
        current['projects'][str(projects[0])] = {str(vault): 'allow'}
        current['actors']['restricted'] = {'default': 'allow', 'roots': {str(tree): 'deny'}}
        config.write_text(json.dumps(current))
        command('open', 'vault:answer.md', actor='peer', expected=3)
        command('open', 'local:private.md', actor='peer', expected=3)
        command('open', 'local:private.md', actor='restricted', expected=3)
        assert 'Private checkout' in command('open', 'local:private.md', actor='coin')
        current['roots']['checkout'] = {'path': str(tree), 'access': 'force-private'}
        config.write_text(json.dumps(current))
        command('open', 'local:private.md', actor='coin', expected=3)
        del current['roots']['checkout']
        config.write_text(json.dumps(current))
        # A new worktree's actor grant must not override a nested denial.
        work = base / 'other checkout' / '.knowledge'
        restricted = work / 'what' / 'is'
        restricted.mkdir(parents=True)
        current = json.loads(config.read_text())
        current['roots']['restricted'] = {'path': str(restricted), 'access': 'deny'}
        config.write_text(json.dumps(current))
        command('add', 'what is blocked', 'No.', '--root', str(work),
                '--dry-run', actor='coin', expected=3)
        assert not (restricted / 'blocked.md').exists()
        result = json.loads(command('add', 'how to test', 'Yes.', '--root', str(work),
                                    '--json', actor='coin'))
        assert result['address'] == f'{work}:how/to/test.md'
        command('add', 'what is blocked', 'No.', '--root', str(work), actor='coin', expected=3)
        assert not (restricted / 'blocked.md').exists()
        command('open', result['address'], actor='another-bot', expected=3)
        command('open', 'vault:answer.md', actor='bad actor', expected=2)
        current['actors'] = {'coin': ['allow']}; config.write_text(json.dumps(current))
        command('open', 'vault:answer.md', actor='coin', expected=2)
        current['actors'] = {}; config.write_text(json.dumps(current))
        command('open', 'vault:answer.md', actor='coin', expected=3)
    print('actor identity and MCP isolation checks passed')


if __name__ == '__main__':
    main()
