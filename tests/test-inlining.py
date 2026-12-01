#!/usr/bin/env python3
"""Inlining renders at read boundaries; storage, inspections and moves stay safe."""
import atexit
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import time

CLI = Path(__file__).resolve().parents[1] / 'tools/kt'


def cross_device_directory(base):
    """Pick a temporary directory on a different filesystem for EXDEV moves."""
    for candidate in ('/dev/shm', '/run/shm', '/tmp'):
        try:
            probe = tempfile.mkdtemp(dir=candidate)
        except OSError:
            continue
        if os.stat(probe).st_dev != os.stat(base).st_dev:
            os.rmdir(probe)
            return candidate
        os.rmdir(probe)
    raise RuntimeError('no second filesystem is available to exercise a cross-device move')


with tempfile.TemporaryDirectory(prefix='kt-inline-') as temporary:
    base = Path(temporary)
    root = base / 'project/.knowledge'
    other = base / 'other/.knowledge'
    private = base / 'private/.knowledge'
    global_root = base / 'global'
    cross_parent = Path(tempfile.mkdtemp(prefix='kt-inline-cross-', dir=cross_device_directory(base)))
    atexit.register(shutil.rmtree, cross_parent, True)
    crossfs = cross_parent / '.knowledge'
    for directory in (root, other, private, global_root, crossfs):
        directory.mkdir(parents=True)
    config = base / 'config.json'
    config.write_text(json.dumps({'roots': {
        'home-tree': {'path': str(root), 'access': 'allow'},
        'other': {'path': str(other), 'access': 'allow'},
        'crossfs': {'path': str(crossfs), 'access': 'allow'},
        'private': {'path': str(private), 'access': 'force-private'}}, 'projects': {}}))
    env = {**os.environ, 'KT_CONFIG': str(config), 'KT_GLOBAL_ROOT': str(global_root),
           'KT_ACCESS_STATE_DIR': str(base / 'access'), 'KT_REWRITE_STATE_DIR': str(base / 'rewrites')}

    def write(relative, body, directory=root, metadata='status: green'):
        path = directory / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('---\n' + metadata + '\n---\n\n' + body)
        return path

    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest()

    def run(*arguments, expected=0, cwd=None):
        result = subprocess.run([str(CLI), *arguments], cwd=cwd or root.parent,
                                env=env, text=True, capture_output=True)
        assert result.returncode == expected, (arguments, result.stdout, result.stderr)
        return result

    def read(address):
        return json.loads(run('open', '--json', address).stdout)

    child = write('what/is/child.md', 'CHILD ANSWER.\n')
    write('what/is/child.md', 'WRONG ROOT.\n', global_root)
    parent = write('what/is/parent.md', 'Before.\n![[what/is/child.md]]\nAfter.\n')
    original = parent.read_bytes()
    result = read('local:what/is/parent.md')
    assert result['source'] == 'Before.\n![[what/is/child.md]]\nAfter.\n'
    assert result['revision'] == digest(parent) and parent.read_bytes() == original
    assert result['rendered'].index('Before.') < result['rendered'].index('CHILD ANSWER.') < result['rendered'].index('After.')
    assert '<!-- kt:inline begin local:what/is/child.md revision=' in result['rendered']
    assert result['inlines'] == [{'address': 'local:what/is/child.md', 'revision': digest(child)}]
    assert 'CHILD ANSWER.' in run('--lean', 'open', 'local:what/is/parent.md').stdout
    assert 'CHILD ANSWER.' in run('--lean', 'what', 'is', 'parent').stdout
    assert 'CHILD ANSWER.' not in run('open', '--raw', 'local:what/is/parent.md').stdout
    assert read('local:what/is/parent.md')['source'] == json.loads(run('open', '--raw', '--json', 'local:what/is/parent.md').stdout)['source']
    run('rewrite', 'local:what/is/parent.md', digest(parent), result['rendered'], expected=2)
    assert parent.read_bytes() == original

    # Ordinary links, embedded text, fenced examples, indentation and comments do not inline.
    literal = write('what/is/literal.md', '[child](what/is/child.md)\n[[what/is/child.md]]\n'
                    'Text ![[what/is/child.md]]\n```md\n![[what/is/child.md]]\n```\n'
                    '~~~markdown\n![[what/is/child.md]]\n~~~\n    ![[what/is/child.md]]\n'
                    '<!--\n![[what/is/child.md]]\n-->\n')
    assert not read('local:what/is/literal.md')['inlines']
    assert 'CHILD ANSWER.' not in read('local:what/is/literal.md')['rendered']

    # Root-relative references stay with their containing leaf, even across roots and nested inlining.
    write('what/is/grandchild.md', 'GRANDCHILD.\n', other)
    write('what/is/foreign.md', '![[local:what/is/grandchild.md]]\n', other)
    cross = write('what/is/cross.md', '![[other:what/is/foreign.md]]\n')
    assert 'GRANDCHILD.' in read('local:what/is/cross.md')['rendered']
    write('what/is/secret.md', 'NEVER LEAK THIS.', private)
    cross.write_text('![[private:what/is/secret.md]]\n![[what/is/missing.md]]\n![[../escape.md]]\n')
    result = read('local:what/is/cross.md')
    assert result['rendered'].count('Inline unavailable:') == 3
    assert 'NEVER LEAK' not in result['rendered'] and 'WRONG ROOT' not in result['rendered']
    assert str(private) not in result['rendered']

    # Stack-based detection permits repeated siblings and stops cycles, including hardlink aliases.
    child.write_text('![[what/is/parent.md]]\n')
    assert 'Circular inline reference stopped.' in read('local:what/is/parent.md')['rendered']
    child.write_text('![[what/is/alias.md]]\n')
    os.link(child, root / 'what/is/alias.md')
    assert 'Circular inline reference stopped.' in read('local:what/is/child.md')['rendered']
    (root / 'what/is/alias.md').unlink()
    child.write_text('CHILD ANSWER.\n')
    parent.write_text('![[what/is/child.md]]\n![[what/is/child.md]]\n')
    assert read('local:what/is/parent.md')['rendered'].count('CHILD ANSWER.') == 2
    child.write_text('---\nstatus: yellow\n---\n\nCHILD ANSWER.\n')
    assert 'yellow leaf' in read('local:what/is/parent.md')['rendered']

    # Expansion limits fail explicitly while a complete source read remains available.
    limited = write('what/is/limited.md', '![[what/is/child.md]]\n' * 129)
    failure = run('open', 'local:what/is/limited.md', expected=2)
    assert 'expansion limit exceeded' in failure.stderr
    assert run('open', '--raw', 'local:what/is/limited.md').stdout.count('![[what/is/child.md]]') == 129
    limited.unlink()
    for number in range(34):
        write(f'chain/{number}.md', f'![[chain/{number + 1}.md]]\n' if number < 33 else 'END.\n')
    assert 'expansion limit exceeded' in run('open', 'local:chain/0.md', expected=2).stderr
    for leaf in (root / 'chain').glob('*.md'):
        leaf.unlink()

    # Inspection commands consume only stored text. Child proofs never become parent proofs.
    child.write_text('---\nstatus: green\n---\n\n' + 'word ' * 1001 + '2026-10-01 ' * 6 +
                     '\nA failing child assertion.\n\nProof:\n\n```sh\nexit 1\n```\n')
    audit = run('audit', '--local').stdout
    assert 'local:what/is/child.md' in audit and 'local:what/is/parent.md' not in audit
    assert 'local:what/is/parent.md' not in run('grep', 'A failing child assertion.').stdout
    assert '0 total' in run('prove', '--local', '--no-stamp', 'parent').stdout
    assert '0 brown' in run('prove', '--local', '--no-stamp', 'parent').stdout
    run('prove', '--local', '--no-stamp', 'child', expected=1)
    assert len(read('local:what/is/parent.md')['source'].split()) == 2
    child.write_text('CHILD ANSWER.\n')

    # Rename retargets real directives, leaving ordinary references and examples untouched.
    parent.write_text('![[what/is/child.md]]\n[ordinary](what/is/child.md)\n```\n![[what/is/child.md]]\n```\n')
    external = write('what/is/referrer.md', '![[home-tree:what/is/child.md]]\n', other)
    snapshots = {path: path.read_bytes() for path in (child, parent, external)}
    preview = run('mv', 'local:what/is/child.md', 'local:what/is/renamed.md', '--expect', digest(child), '--dry-run').stdout
    assert 'repair inline references' in preview
    assert all(path.read_bytes() == data for path, data in snapshots.items())
    run('mv', 'local:what/is/child.md', 'local:what/is/renamed.md', '--expect', '0' * 64, expected=4)
    run('mv', 'local:what/is/child.md', 'local:what/is/renamed.md', '--expect', digest(child))
    renamed = root / 'what/is/renamed.md'
    assert not child.exists() and renamed.read_text() == 'CHILD ANSWER.\n'
    assert parent.read_text().count('![[what/is/renamed.md]]') == 1
    assert '[ordinary](what/is/child.md)' in parent.read_text()
    assert '```\n![[what/is/child.md]]\n```' in parent.read_text()
    assert 'renamed.md' in external.read_text()
    assert 'CHILD ANSWER.' in read('local:what/is/parent.md')['rendered']
    run('rm', 'local:what/is/renamed.md', '--expect', digest(renamed), expected=2)
    run('combine', 'local:what/is/renamed.md', '-o', 'local:what/is/combined.md', expected=2)
    assert renamed.exists() and not (root / 'what/is/combined.md').exists()

    # Shared referrer inodes are repaired once and remain hardlinked.
    shared = write('aaa/shared.md', '![[what/is/renamed.md]]\n')
    shared_alias = root / 'bbb/shared.md'
    shared_alias.parent.mkdir()
    os.link(shared, shared_alias)
    before_inode = shared.stat().st_ino
    run('mv', 'local:what/is/renamed.md', 'local:what/is/renamed-again.md', '--expect', digest(renamed))
    assert shared.stat().st_ino == before_inode and shared.samefile(shared_alias)
    assert 'renamed-again.md' in shared.read_text()
    renamed = root / 'what/is/renamed-again.md'
    run('mv', 'local:what/is/renamed-again.md', 'local:what/is/renamed.md', '--expect', digest(renamed))
    renamed = root / 'what/is/renamed.md'

    # Cross-root movement preserves root-local outgoing meaning and rebases a self-reference.
    outgoing = write('what/is/outgoing.md', '![[what/is/renamed.md]]\n![[local:what/is/outgoing.md]]\n')
    inode = outgoing.stat().st_ino
    run('mv', 'local:what/is/outgoing.md', 'other:what/is/moved.md', '--expect', digest(outgoing))
    moved = other / 'what/is/moved.md'
    assert moved.stat().st_ino == inode
    assert '![[home-tree:what/is/renamed.md]]' in moved.read_text()
    assert '![[what/is/moved.md]]' in moved.read_text()
    rendered = read('other:what/is/moved.md')['rendered']
    assert 'CHILD ANSWER.' in rendered and 'Circular inline reference stopped.' in rendered
    assert 'CHILD ANSWER.' in json.loads(run('open', '--json', 'local:what/is/moved.md', cwd=other.parent).stdout)['rendered']

    unregistered = base / 'unregistered/.knowledge'
    unregistered.mkdir(parents=True)
    unregistered_leaf = write('what/is/unregistered.md', '![[what/is/target.md]]\n', unregistered)
    write('what/is/target.md', 'Target.\n', unregistered)
    result = run('mv', 'local:what/is/unregistered.md', 'other:what/is/unsafe.md',
                 '--expect', digest(unregistered_leaf), cwd=unregistered.parent, expected=2)
    assert 'register' in result.stderr and unregistered_leaf.exists()
    assert not (other / 'what/is/unsafe.md').exists()

    # Failures detected after writes preserve original files. A cross-device
    # destination (different filesystem) makes the tool copy, so a concurrent
    # edit is observable between the destination save and the final checks.
    source = write('what/is/fault.md', 'word ' * 2_500_000)
    referrer = write('what/is/fault-referrer.md', '![[what/is/fault.md]]\n')
    referrer_before = referrer.read_bytes()
    target = crossfs / 'what/is/fault-destination.md'

    def move_while(action):
        process = subprocess.Popen(
            [str(CLI), 'mv', 'local:what/is/fault.md', 'crossfs:what/is/fault-destination.md',
             '--expect', digest(source)], cwd=root.parent, env=env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        deadline = time.monotonic() + 30
        while process.poll() is None and not target.exists() and time.monotonic() < deadline:
            time.sleep(0.0002)
        if target.exists():
            action()
        stdout, stderr = process.communicate()
        return process.returncode, stdout + stderr

    code, output = move_while(lambda: source.write_text('concurrent update'))
    assert code != 0 and 'changed' in output, output
    assert not target.exists() and source.read_text() == 'concurrent update'
    assert referrer.read_bytes() == referrer_before

    source.write_text('word ' * 2_500_000)
    expected_source = source.read_bytes()
    referrer.write_text('![[what/is/fault.md]]\n')
    referrer_before = referrer.read_bytes()

    def block_unlink():
        os.chmod(source.parent, 0o500)
    try:
        code, output = move_while(block_unlink)
    finally:
        os.chmod(source.parent, 0o700)
    assert code != 0 and 'cannot remove source leaf' in output, output
    assert source.read_bytes() == expected_source and not target.exists()
    assert referrer.read_bytes() == referrer_before

    # Same recovery contract when an EXDEV forces exclusive-copy movement.
    ok_source = write('what/is/fault-ok.md', 'KEEP SOURCE.\n')
    ok_referrer = write('what/is/fault-ok-referrer.md', '![[what/is/fault-ok.md]]\n')
    run('mv', 'local:what/is/fault-ok.md', 'crossfs:what/is/ok-destination.md',
        '--expect', digest(ok_source))
    assert not ok_source.exists() and (crossfs / 'what/is/ok-destination.md').exists()
    assert 'ok-destination.md' in ok_referrer.read_text()

    # --refs appends whole referenced leaves after the answer: nearest first, each once, budgeted.
    write('how/to/near.md', 'NEAR. Then `how/to/far.md` and [[how/to/hub.md]].\n')
    write('how/to/far.md', 'FAR. Deeper: how/to/deepest.md\n')
    write('how/to/deepest.md', 'DEEPEST.\n')
    write('how/to/inlined.md', 'INLINED. Cites how/to/via-inline.md\n')
    write('how/to/via-inline.md', 'VIA INLINE.\n')
    write('how/to/secret.md', 'SECRET.\n', private)
    hub = write('how/to/hub.md', 'HUB cites [near](how/to/near.md), how/to/near.md again, '
                'private:how/to/secret.md, missing/leaf.md and README.md.\n'
                '![[how/to/inlined.md]]\n```sh\ncat how/to/deepest.md\n```\n')
    hub_before = hub.read_bytes()
    assert 'NEAR.' not in read('local:how/to/hub.md')['rendered'], 'references expand only on request'
    one = json.loads(run('open', '--json', '--refs', '1', 'local:how/to/hub.md').stdout)
    assert [item['address'] for item in one['references']] == ['local:how/to/near.md', 'local:how/to/via-inline.md']
    assert all(item['depth'] == 1 for item in one['references']) and one['omitted'] == []
    assert one['revision'] == digest(hub) and one['source'] == hub_before.decode().split('---\n\n', 1)[1]
    rendered = one['rendered']
    assert rendered.index('HUB cites') < rendered.index('<!-- kt:refs begin -->') < rendered.index('NEAR.')
    assert rendered.count('INLINED.') == 1, 'inlined owners are not repeated as references'
    assert 'SECRET.' not in rendered and 'FAR.' not in rendered and 'DEEPEST.' not in rendered
    assert '[Begin reference: local:how/to/near.md; revision=' + digest(root / 'how/to/near.md') + '; depth=1]' in rendered
    two = json.loads(run('open', '--json', '--refs', '2', 'local:how/to/hub.md').stdout)
    assert [(item['address'], item['depth']) for item in two['references']][-1] == ('local:how/to/far.md', 2)
    assert 'DEEPEST.' not in two['rendered'] and two['rendered'].count('HUB cites') == 1
    three = json.loads(run('open', '--json', '--refs', '3', 'local:how/to/hub.md').stdout)
    assert three['references'][-1]['address'] == 'local:how/to/deepest.md'
    assert sum(item['address'] == 'local:how/to/hub.md' for item in three['references']) == 0, 'cycles stop at the reader'
    tight = json.loads(run('open', '--json', '--refs', '3', '--refs-budget', '400', 'local:how/to/hub.md').stdout)
    assert len(tight['references']) == 1 and tight['omitted'] == ['local:how/to/via-inline.md']
    assert 'omitted by the 400-byte budget' in tight['rendered'] and 'VIA INLINE.' not in tight['rendered']
    assert 'Omitted by budget, read separately if needed: local:how/to/via-inline.md' in tight['rendered']
    assert 'NEAR.' in run('--lean', 'open', '--refs', '1', 'local:how/to/hub.md').stdout
    run('open', '--raw', '--refs', '1', 'local:how/to/hub.md', expected=2)
    run('open', '--refs', '9', 'local:how/to/hub.md', expected=2)
    run('open', '--refs', '1', '--refs-budget', '0', 'local:how/to/hub.md', expected=2)
    run('rewrite', 'local:how/to/hub.md', digest(hub), one['rendered'], expected=2)
    assert hub.read_bytes() == hub_before, 'reference expansion never writes or stores generated regions'

print('inlining checks passed')
