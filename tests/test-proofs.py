#!/usr/bin/env python3
"""Integration checks for timeless proof markers and leaf lifecycle status."""

import hashlib
import json
import os
from datetime import datetime, timedelta, timezone
from pathlib import Path
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parents[1] / "tools"
COMMAND = [str(TOOLS / "kt"), "prove"]


def run(root, *arguments, expected=0, environment=None, watchdog=None):
    result = subprocess.run([*COMMAND, "--root", str(root), *arguments],
                            capture_output=True, text=True, cwd=root.parent, timeout=watchdog,
                            env={**os.environ, **(environment or {}), "KT_CONFIG": str(root.parent / "access.json")})
    assert result.returncode == expected, (result.stdout, result.stderr)
    return result


with tempfile.TemporaryDirectory(prefix="proof-duplicate-test-") as temporary:
    base = Path(temporary)
    caller = base / "caller"
    caller.mkdir()
    project = base / "repo"
    tree = project / ".knowledge"
    tree.mkdir(parents=True)
    readme = project / "README.md"
    readme.write_text("Repository documentation.\n")
    (project / "source.c").touch()
    (tree / "owner.md").write_text("Run from the owning project.\n\nProof:\n\n```bash\n"
                                  "test -f source.c\necho ok >> runs\n```\n")
    registry = base / "registry.json"
    registry.write_text(json.dumps({"roots": {
        "repo": {"path": str(project), "access": "allow"},
        "tree": {"path": str(tree), "access": "allow"}}}))
    env = {**os.environ, "KT_CONFIG": str(registry), "KT_GLOBAL_ROOT": str(tree)}
    result = subprocess.run(COMMAND, cwd=caller, env=env, capture_output=True, text=True)
    assert result.returncode == 0 and "skipping project directory" in result.stderr, result
    assert (project / "runs").read_text() == "ok\n"
    result = subprocess.run([*COMMAND, "--root", project], cwd=caller, env=env, capture_output=True, text=True)
    assert result.returncode == 2 and "select its .knowledge" in result.stderr, result
    assert readme.read_text() == "Repository documentation.\n"
    assert (project / "runs").read_text() == "ok\n"
    # Labels select the registered tree, even with a same-named directory.
    (caller / "tree").mkdir()
    result = subprocess.run([*COMMAND, "--root", "tree", "--no-stamp"], cwd=caller,
                            env=env, capture_output=True, text=True)
    assert result.returncode == 0 and (project / "runs").read_text() == "ok\nok\n", result
    result = subprocess.run([*COMMAND, "--root", "./tree"], cwd=caller,
                            env=env, capture_output=True, text=True)
    assert result.returncode == 3 and str(caller / "tree") in result.stderr, result
    result = subprocess.run([*COMMAND, "--root", "no-such-tree"], cwd=caller,
                            env=env, capture_output=True, text=True)
    assert result.returncode == 2 and "no-such-tree" in result.stderr, result
    assert not result.stdout and (project / "runs").read_text() == "ok\nok\n"

with tempfile.TemporaryDirectory(prefix="proof-utf8-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    (root / "unicode.md").write_text(
        "Verbose diagnostics.\n\nProof:\n\n```python\n"
        "import sys\nprint('界' * 1500)\nprint('x' + '🌍' * 1100, file=sys.stderr)\n"
        "raise SystemExit(1)\n```\n")
    report = run(root, "--no-stamp", "--verbose", expected=1).stdout
    assert "stdout: " + "界" * 1365 + "\n... output truncated" in report
    assert "stderr: x" + "🌍" * 1023 + "\n... output truncated" in report

with tempfile.TemporaryDirectory(prefix="proof-stdin-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    (root / "stdin.md").write_text(
        "Noninteractive proof.\n\nProof:\n\n```python\n"
        "import sys\nassert sys.stdin.read() == ''\n```\n")
    with tempfile.TemporaryFile() as caller:
        caller.write(b"next caller record\n")
        caller.seek(0)
        result = subprocess.run([*COMMAND, "--local", "--no-stamp"], cwd=root.parent,
                                stdin=caller, capture_output=True, text=True,
                                env={**os.environ, "KT_CONFIG": str(root.parent / "access.json")})
        assert caller.read() == b"next caller record\n", result
        assert result.returncode == 0 and "1 valid" in result.stdout, result

with tempfile.TemporaryDirectory(prefix="proof-shell-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    startup = root.parent / "startup"
    startup.write_text('echo "unexpected shell startup" >&2; exit 19\n')
    leaf = root / "shell.md"
    leaf.write_text("Strict shell fixture.\n\nProof:\n\n```bash\n[[ $- == *u* && $- == *e* && -o pipefail && ! -o noclobber ]]\n"
                    "test \"$PROJECT_SETTING\" = kept\nbash -c 'true'\n```\n")
    run(root, "--no-stamp", environment={"BASH_ENV": str(startup), "PROJECT_SETTING": "kept",
                                         "SHELLOPTS": "noclobber"})
    leaf.write_text("Diagnostic fixture.\n\nProof:\n\n```python\nimport sys\nprint('STDOUT_ONLY')\n"
                    "print('EARLY_MARKER' + 'X' * 3000, file=sys.stderr)\n"
                    "print('FINAL_CAUSE', file=sys.stderr)\nsys.exit(17)\n```\n")
    failure = run(root, "--no-stamp", expected=1)
    assert "local:shell.md" in failure.stderr and "exit 17" in failure.stderr
    assert f"cwd={root.parent}" in failure.stderr
    assert "FINAL_CAUSE" in failure.stderr and len(failure.stderr) < 1500
    assert "STDOUT_ONLY" not in failure.stderr and "EARLY_MARKER" not in failure.stderr
    assert "FINAL_CAUSE" not in failure.stdout

with tempfile.TemporaryDirectory(prefix="proof-marker-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    leaf = root / "fact.md"
    original = ("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n"
                "checked_at: '2000-01-01T00:00:00+00:00'\n"
                "expires_at: '2099-01-01T00:00:00+00:00'\n---\n\n"
                "A passing assertion.\n\nProof:\n\n```bash\ntest 1 -eq 1\n```\n\n"
                "A failing assertion.\n\nProof:\n\n```bash\nfalse\n```\n")
    leaf.write_text(original)
    linked = Path(temporary) / "SKILL.md"
    os.link(leaf, linked)

    run(root, "--no-stamp", expected=1)
    assert leaf.read_text() == original
    run(root, expected=1)
    updated = leaf.read_text()
    assert updated.count("\nProof:\n") == 2
    assert "checked_at: '2000-01-01T00:00:00+00:00'" in updated
    assert "status: brown" in updated
    assert linked.read_text() == updated and linked.samefile(leaf)
    stable_mtime = leaf.stat().st_mtime_ns
    run(root, expected=1)
    assert leaf.read_text() == updated and leaf.stat().st_mtime_ns == stable_mtime

    legacy = ("Legacy assertions.\n\nProof: (verified at _)\n\n```bash\ntrue\n```\n\n"
              "Another legacy assertion.\n\n"
              "Proof: (verified at 2026-09-12T12:00:00+00:00)\n\n"
              "```bash\ntrue\n```\n\nA formerly failing legacy assertion.\n\n"
              "Proof: (falsified at 2026-09-12T12:00:00+00:00)\n\n"
              "```bash\ntrue\n```\n")
    leaf.write_text(legacy)
    run(root, "--no-stamp")
    assert leaf.read_text() == legacy, "read-only proving must not migrate legacy markers"
    run(root)
    migrated = leaf.read_text()
    assert migrated.count("\nProof:\n") == 3
    assert "verified at" not in migrated and "falsified at" not in migrated

    leaf.write_text(updated.replace("false", "test 2 -eq 2"))
    run(root, expected=1)
    assert leaf.read_text().count("\nProof:\n") == 2
    assert "status: brown" in leaf.read_text(), "passing proofs cannot validate an unflagged leaf"
    reviewed = subprocess.run([str(TOOLS / "kt"), "renew", str(leaf),
                              hashlib.sha256(leaf.read_bytes()).hexdigest()],
                             capture_output=True, text=True, cwd=root.parent)
    assert reviewed.returncode == 0, reviewed.stderr
    run(root)
    assert "status: green" in leaf.read_text()

    leaf.write_text("Malformed.\n\nProof: decorated\n\n```bash\ntrue\n```\n")
    run(root, expected=1)
    assert "status: brown" in leaf.read_text()
    assert "Proof: decorated" in leaf.read_text()

    leaf.write_text("Instructions only.\n\n```bash\ntrue\n```\n")
    unproved = leaf.read_text()
    run(root)
    assert "status: green" in leaf.read_text() and unproved in leaf.read_text()

    leaf.write_text("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\nname: test\n---\n\nBad.\n\nProof:\n\n```bash\nfalse\n```\n")
    run(root, expected=1)
    assert "status: brown" in leaf.read_text()

    leaf.write_text(
        "---\nstatus: brown\nrevised_at: '2026-09-12T12:00:00+00:00'\nverifiable: true\n---\n\n"
        "A fully proved concrete fact.\n\nProof:\n\n```bash\ntest 3 -eq 3\n```\n")
    run(root)
    verified = leaf.read_text()
    assert "checked_at:" not in verified
    assert verified.count("\nProof:\n") == 1
    assert "status: green" in verified
    stable = leaf.read_text()
    stable_mtime = leaf.stat().st_mtime_ns
    run(root)
    assert leaf.read_text() == stable
    assert leaf.stat().st_mtime_ns == stable_mtime, "unchanged evaluation must not write"

    leaf.write_text(
        "---\nverifiable: true\nstatus: yellow\n"
        "expires_at: '2000-01-01T00:00:00+00:00'\n---\n\n"
        "The complete claim is proved.\n\nProof:\n\n```bash\ntest 4 -eq 4\n```\n")
    run(root)
    assert "status: green" in leaf.read_text() and "checked_at:" not in leaf.read_text()
    leaf.write_text(leaf.read_text().replace("test 4 -eq 4", "false"))
    run(root, expected=1)
    assert "status: brown" in leaf.read_text()
    leaf.write_text(leaf.read_text().replace("false", "test 4 -eq 4"))
    run(root)
    assert "status: green" in leaf.read_text()

    leaf.write_text("---\nverifiable: true\n---\n\nClaim without a proof.\n")
    run(root, expected=1)
    assert "status: brown" in leaf.read_text()

    leaf.write_text("---\nverifiable: perhaps\n---\n\nClaim.\n\nProof:\n\n```bash\ntrue\n```\n")
    run(root, expected=1)
    assert "status: brown" in leaf.read_text()

with tempfile.TemporaryDirectory(prefix="leaf-state-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    checked_now = datetime.now(timezone.utc)
    current_check = checked_now.isoformat()
    expired_check = (checked_now - timedelta(weeks=3)).isoformat()
    (root / "green.md").write_text(
        f"---\nstatus: green\nrevised_at: '{current_check}'\nchecked_at: '{current_check}'\nexpires_every: '2 weeks'\n---\n\nCurrent.\n")
    (root / "expired.md").write_text(
        f"---\nstatus: green\nrevised_at: '{expired_check}'\nchecked_at: '{expired_check}'\nexpires_every: 'two weeks'\n---\n\nOld.\n")
    (root / "default-green.md").write_text("A non-verifiable plan is green by default.\n")
    (root / "explicit-yellow.md").write_text("---\nstatus: yellow\nexpires_every: '2 weeks'\n---\n\nNeeds review.\n")
    result = run(root, "--no-stamp")
    assert result.stdout == ("Leaves: 4 total · 2 green · 2 yellow · 0 brown\n"
                             "Proofs: 0 total · 0 valid · 0 failed · SUCCESS\n")
    assert "yellow local:" not in result.stderr
    run(root)
    assert "status: green" in (root / "green.md").read_text()
    assert (root / "default-green.md").read_text().startswith("---\nstatus: green")
    assert "status: yellow" in (root / "expired.md").read_text()
    assert "status: yellow" in (root / "explicit-yellow.md").read_text()

    expired = root / "expired.md"
    reviewed = subprocess.run([str(TOOLS / "kt"), "renew", str(expired),
                              hashlib.sha256(expired.read_bytes()).hexdigest()],
                             capture_output=True, text=True, cwd=root.parent)
    assert reviewed.returncode == 0, reviewed.stderr
    run(root)
    assert "status: green" in expired.read_text()

    fixed = root / "fixed-deadline.md"
    fixed.write_text("---\nexpires_at: '2000-01-01T00:00:00+00:00'\n---\n\nOne-time review.\n")
    result = run(root)
    assert "2 yellow" in result.stdout and "yellow local:" not in result.stderr
    reviewed = subprocess.run([str(TOOLS / "kt"), "renew", str(fixed),
                              hashlib.sha256(fixed.read_bytes()).hexdigest()],
                             capture_output=True, text=True, cwd=root.parent)
    assert reviewed.returncode == 0, reviewed.stderr
    run(root)
    assert "status: green" in fixed.read_text()

    (root / "brown.md").write_text("Broken.\n\nProof:\n\n```bash\nfalse\n```\n")
    result = run(root, "--no-stamp", expected=1)
    assert result.stdout == ("Leaves: 6 total · 4 green · 1 yellow · 1 brown\n"
                             "Proofs: 1 total · 0 valid · 1 failed · FAIL\n")
    assert "brown local:brown.md" in result.stderr

# A proof that outlives its per-proof timeout leaves its leaf unverified (yellow), not falsified;
# a genuine failure beside it still makes the leaf brown.
with tempfile.TemporaryDirectory(prefix="proof-timeout-test-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    slow = root / "slow.md"
    slow.write_text("---\nstatus: green\n---\n\nA slow assertion.\n\nProof:\n\n```bash\nsleep 5\n```\n\n"
                    "A quick assertion.\n\nProof:\n\n```bash\ntrue\n```\n")
    result = run(root, "--timeout", "0.5")
    assert "status: yellow" in slow.read_text(), slow.read_text()
    assert "1 timed out" in result.stdout and "INCOMPLETE" in result.stdout, result.stdout
    both = root / "both.md"
    both.write_text("---\nstatus: green\n---\n\nA slow assertion.\n\nProof:\n\n```bash\nsleep 5\n```\n\n"
                    "A false assertion.\n\nProof:\n\n```bash\nfalse\n```\n")
    run(root, "--timeout", "0.5", expected=1)
    assert "status: brown" in both.read_text()


# Closing both streams must not let a late success escape the deadline.
with tempfile.TemporaryDirectory(prefix="proof-closed-streams-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    leaf = root / "redirect.md"
    leaf.write_text("Slow check.\n\nProof:\n\n```bash\nexec >/dev/null 2>&1\n"
                    "sleep 1\ntouch late\n```\n\nNext check.\n\nProof:\n\n"
                    "```bash\nexec >/dev/null 2>&1\ntouch next\n```\n")
    result = run(root, "--timeout", "0.25")
    assert "1 timed out" in result.stdout and "INCOMPLETE" in result.stdout, result
    assert "status: yellow" in leaf.read_text()
    assert (root.parent / "next").exists() and not (root.parent / "late").exists()
    for invalid in ("nan", "inf"):
        assert "positive and finite" in run(root, "--timeout", invalid, expected=2).stderr


# A process outside the proof group can keep both writers open after the
# leader exits. The runner must return before that unrelated writer exits.
with tempfile.TemporaryDirectory(prefix="proof-held-streams-") as temporary:
    root = Path(temporary) / ".knowledge"
    root.mkdir()
    leaf = root / "held.md"
    leaf.write_text("Inherited pipes.\n\nProof:\n\n```python\n"
                    "import subprocess\n"
                    "subprocess.Popen(['sleep', '2'], start_new_session=True)\n"
                    "```\n")
    result = run(root, "--timeout", "0.25", watchdog=1.5)
    assert "1 timed out" in result.stdout, result

print("proof marker and lifecycle integration checks passed")
