#!/usr/bin/env python3
"""Standalone revision-checked rewrite, hardlinks, review/proof invalidation."""
from concurrent.futures import ThreadPoolExecutor
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from threading import Barrier
import time

SCRIPT = Path(__file__).resolve().parents[1] / "tools/kt"


def body(text):
    match = re.match(r"\A---\n.*?\n---\n", text, re.S)
    return text[match.end():].lstrip("\n") if match else text


def check_replaced_while_waiting(base, root, env):
    path = root / "waiting.md"
    alias = root / "retained.md"
    digest = hashlib.sha256(b"original").hexdigest()
    for mode, answer, flags in [
        ("replace", "original", ["--print-revision"]),
        ("replace", "changed", ["--dry-run"]),
        ("unlink", "changed", []),
        ("symlink", "changed", []),
    ]:
        path.write_text("original")
        os.link(path, alias)
        with path.open() as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            with subprocess.Popen([str(SCRIPT), "rewrite", "project:waiting.md",
                                   digest, answer, *flags], cwd=base, env=env,
                                  text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as writer:
                try:
                    # Wait for the writer's open, not a scheduling delay.
                    deadline = time.monotonic() + 5
                    while path not in [fd.resolve(strict=False) for fd in
                                       Path(f"/proc/{writer.pid}/fd").iterdir()]:
                        assert writer.poll() is None and time.monotonic() < deadline
                        time.sleep(.005)
                    path.unlink()
                    if mode == "replace":
                        path.write_text("replacement")
                    elif mode == "symlink":
                        path.symlink_to(alias)
                finally:
                    fcntl.flock(held, fcntl.LOCK_UN)
                out, err = writer.communicate(timeout=5)
                assert writer.returncode == 4 and not out, (mode, flags, out, err)
        assert alias.read_text() == "original"
        if mode == "replace":
            assert path.read_text() == "replacement"
        path.unlink(missing_ok=True)
        alias.unlink()


def main():
    with tempfile.TemporaryDirectory(prefix="kt rewrite ") as temporary:
        base = Path(temporary)
        root = base / ".knowledge"
        (root / "where/am").mkdir(parents=True)
        (root / "where/am/i.md").write_text("Standalone tree, no Git repository.")
        path = root / "how/to/test.md"
        original = '''---
status: brown
revised_at: '2026-09-12T12:00:00+00:00'
name: test-skill
---

The first assertion is true.

Proof:

```bash
true
```

The second assertion is true.

Proof:

```bash
true
```
'''
        path.parent.mkdir(parents=True)
        path.write_text(original)
        alias = base / "SKILL.md"
        os.link(path, alias)
        inode = path.stat().st_ino
        env = {**os.environ, "KT_GLOBAL_ROOT": str(base / "global"), "KT_CONFIG": str(base / "registry.json")}

        def run(*args, expected=0, content=None):
            result = subprocess.run([str(SCRIPT), *args], cwd=base, env=env,
                                    input=content, text=True, capture_output=True)
            assert result.returncode == expected, (args, result.stdout, result.stderr)
            return result

        opened = run("open", "project:how/to/test.md")
        token = opened.stderr.strip().removeprefix("Revision: ")
        assert token == hashlib.sha256(path.read_bytes()).hexdigest()
        assert opened.stdout == original
        revised = body(original).replace("The second assertion is true.", "The second assertion is different.")
        preview = run("rewrite", "project:how/to/test.md", token, revised, "--dry-run")
        assert "second assertion is different" in preview.stdout
        assert path.read_text() == original and path.stat().st_ino == inode
        run("rewrite", "project:how/to/test.md", token, revised)
        updated = path.read_text()
        assert "status: brown" in updated and "revised_at:" in updated
        assert updated.count("Proof:") == 2
        assert alias.read_text() == updated and path.stat().st_ino == inode
        run("rewrite", "project:how/to/test.md", token, "stale replacement", expected=4)
        assert path.read_text() == updated
        token = run("open", "project:how/to/test.md").stderr.strip().removeprefix("Revision: ")
        no_op = run("rewrite", "project:how/to/test.md", token, body(updated))
        assert no_op.stdout == "" and no_op.stderr == "" and path.read_text() == updated
        # Proof markers are timeless; changing a predicate leaves the delimiter intact.
        revised = body(updated).replace("```bash\ntrue\n```", "```bash\nfalse\n```", 1)
        run("rewrite", "project:how/to/test.md", token, revised)
        assert path.read_text().count("Proof:") == 2
        # Rewriting does not execute or validate a newly inserted orphan marker.
        token = hashlib.sha256(path.read_bytes()).hexdigest()
        run("rewrite", "project:how/to/test.md", token,
            body(path.read_text()) + "\nProof:\n")
        assert path.read_text().count("Proof:") == 3
        # Body-only input gets current metadata on rewrite.
        bare = root / "bare.md"
        bare.write_text("Old body")
        token = run("open", "project:bare.md").stderr.strip().removeprefix("Revision: ")
        run("rewrite", "project:bare.md", token, "New body\n")
        assert 'status: green' in bare.read_text()
        assert "New body" in bare.read_text()
        fresh = hashlib.sha256(bare.read_bytes()).hexdigest()
        for invalid in ("", "---\nunclosed"):
            run("rewrite", "project:bare.md", fresh, invalid, expected=2)
        run("rewrite", "project:bare.md", "bad", "body", expected=2)
        # Ordinary reads automatically carry the revision; rewrite requires it positionally.
        opened = run("open", "project:how/to/test.md")
        token = opened.stderr.strip().removeprefix("Revision: ")
        before = path.read_text()
        assert token == hashlib.sha256(before.encode()).hexdigest()
        run("rewrite", "project:how/to/test.md", "answer", expected=2)
        run("rewrite", "project:how/to/test.md", "bad", "answer", expected=2)
        run("rewrite", "project:how/to/test.md", token, "Inline answer\nwith multiple lines", "--dry-run")
        assert path.read_text() == before
        rewritten = run("rewrite", "project:how/to/test.md", token, "Inline answer\nwith multiple lines")
        assert rewritten.stdout == ""
        assert rewritten.stderr == ""
        assert path.stat().st_ino == inode and alias.read_text() == path.read_text()
        assert "Inline answer\nwith multiple lines" in path.read_text()
        assert 'status: brown' in path.read_text() and "revised_at:" in path.read_text()
        run("rewrite", "project:how/to/test.md", token, "stale", expected=4)
        current = path.read_text()
        token = hashlib.sha256(current.encode()).hexdigest()
        no_op = run("rewrite", "project:how/to/test.md", token, body(current))
        assert no_op.stdout == "" and no_op.stderr == ""
        reported = run("rewrite", "project:how/to/test.md", token, body(current), "--print-revision")
        assert reported.stdout == f"Revision: {token}\n" and not reported.stderr
        preview = run("rewrite", "project:how/to/test.md", token, "Preview", "--print-revision", "--dry-run")
        assert "Revision:" not in preview.stdout and path.read_text() == current
        reported = run("rewrite", "project:how/to/test.md", token, "Committed", "--print-revision")
        token = hashlib.sha256(path.read_bytes()).hexdigest()
        assert reported.stdout == f"Revision: {token}\n" and not reported.stderr
        for invalid in ("", "---\nunclosed"):
            run("rewrite", "project:how/to/test.md", token, invalid, expected=2)
        run("rewrite", "project:missing.md", token, "answer", expected=2)
        # Oversized proposals always fail without changing the leaf.
        long_leaf = root / "long.md"
        def words(count, word="knowledge"):
            return " ".join([word] * count) + "\n"

        def seed(count):
            long_leaf.write_text(words(count))
            return hashlib.sha256(long_leaf.read_bytes()).hexdigest()

        def grow(token, count, expected=0, address="project:long.md", **options):
            return run("rewrite", address, token, words(count), expected=expected, **options)

        # Audit and rewrite share the same whitespace boundary.
        digest = seed(499)
        grow(digest, 500)
        digest = hashlib.sha256(long_leaf.read_bytes()).hexdigest()
        before = long_leaf.read_bytes()
        unicode_body = "a/b_c.md\t**\u00a0→\u2003`fn(x)`\n" * 125 + "extra"
        rejected = run("rewrite", "project:long.md", digest, unicode_body, expected=5)
        assert "501 words" in rejected.stderr and long_leaf.read_bytes() == before
        for count in (501, 501, 1001, 2001, 2001, 2001, 2001):
            rejected = grow(digest, count, expected=5)
            assert "hard limit 500" in rejected.stderr and "![[address]]" in rejected.stderr
            assert long_leaf.read_bytes() == before
        run("rewrite", "project:long.md", digest, words(501), "--dry-run", expected=5)
        run("rewrite", "project:long.md", digest, words(501), "--force", expected=2)
        digest = seed(1000)
        grow(digest, 999, expected=5)
        grow(digest, 1000, expected=5)
        run("rewrite", "project:long.md", digest, words(1000), "--expires-every", "1d", expected=5)
        os.link(long_leaf, root / "long-alias.md")
        grow(digest, 501, expected=5, address="project:long-alias.md")
        candidates = [words(500, f"writer-{i}") for i in range(6)]
        start = Barrier(len(candidates), timeout=10)

        def compete(i):
            address = "project:long-alias.md" if i % 2 else "project:long.md"
            start.wait()
            return subprocess.run([str(SCRIPT), "rewrite", address, digest,
                                   candidates[i], "--print-revision"], cwd=base,
                                  env=env, text=True, capture_output=True, timeout=10)

        with ThreadPoolExecutor(max_workers=len(candidates)) as pool:
            results = list(pool.map(compete, range(len(candidates))))
        codes = [r.returncode for r in results]
        diagnostics = [(r.returncode, r.stdout, r.stderr) for r in results]
        assert sorted(codes) == [0, 4, 4, 4, 4, 4], diagnostics
        assert all(not r.stdout for r in results if r.returncode), diagnostics
        winner = codes.index(0)
        assert long_leaf.samefile(root / "long-alias.md")
        assert body(long_leaf.read_text()) == candidates[winner]
        committed = hashlib.sha256(long_leaf.read_bytes()).hexdigest()
        assert results[winner].stdout == f"Revision: {committed}\n", diagnostics
        grow(committed, 501, expected=5)
        check_replaced_while_waiting(base, root, env)
        # Symlink aliases cannot be used for mutation; denied roots stay denied.
        (root / "alias.md").symlink_to(bare)
        run("rewrite", "project:alias.md", fresh, "body", expected=2)
        config = {"roots": {"blocked": {"path": str(root), "access": "deny"}}}
        Path(env["KT_CONFIG"]).write_text(json.dumps(config))
        run("open", "project:bare.md", expected=3)
        run("rewrite", "project:bare.md", fresh, "body", expected=3)
        assert "New body" in bare.read_text()
    print("rewrite integration checks passed")


if __name__ == "__main__":
    main()
