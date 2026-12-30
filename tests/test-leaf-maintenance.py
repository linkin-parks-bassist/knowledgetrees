#!/usr/bin/env python3
"""Leaf maintenance behavior without Git or an interactive editor."""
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

REPO = Path(__file__).resolve().parents[1]
CLI = REPO / "tools/kt"


def cross_device_directory(base):
    """Pick a temporary directory on a different filesystem for EXDEV moves."""
    for candidate in ("/dev/shm", "/run/shm", "/tmp"):
        try:
            probe = tempfile.mkdtemp(dir=candidate)
        except OSError:
            continue
        if os.stat(probe).st_dev != os.stat(base).st_dev:
            os.rmdir(probe)
            return candidate
        os.rmdir(probe)
    raise RuntimeError("no second filesystem is available to exercise a cross-device move")


with tempfile.TemporaryDirectory(prefix="kt-maintenance-") as temporary:
    base = Path(temporary)
    root = base / ".knowledge"
    root.mkdir()
    cross_parent = Path(tempfile.mkdtemp(prefix="kt-crossfs-", dir=cross_device_directory(base)))
    atexit.register(shutil.rmtree, cross_parent, True)
    outside = cross_parent / "elsewhere/.knowledge"
    outside.mkdir(parents=True)
    assert outside.stat().st_dev != root.stat().st_dev
    private = base / "hidden/.knowledge"
    private.mkdir(parents=True)
    secret = private / "fact.md"
    secret.write_text("private payload")
    config = base / "access.json"
    config.write_text(json.dumps({"dangerously_skip_permissions": True, "roots": {
        "outside": {"path": str(outside), "access": "ask"},
        "hidden": {"path": str(private), "access": "force-private"}}}))
    env = {**os.environ, "KT_CONFIG": str(config), "KT_GLOBAL_ROOT": str(base / "global")}
    def run(*args, expected=0):
        result = subprocess.run([str(CLI), *args], cwd=base, env=env,
                                capture_output=True, text=True)
        assert result.returncode == expected, (args, result.stdout, result.stderr)
        if expected == 0 and "--dry-run" not in args:
            assert result.stdout == "" and result.stderr == "", (args, result.stdout, result.stderr)
        return result.stdout + result.stderr
    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest()

    source = root / "what/is/first.md"
    source.parent.mkdir(parents=True)
    first = "---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nFirst answer.\n\nA true assertion.\n\nProof:\n\n```bash\ntest 1 -eq 1\n```\n"
    source.write_text(first)
    alias = base / "alias.md"
    os.link(source, alias)
    original_inode = source.stat().st_ino
    destination = root / "what/is/moved.md"
    run("mv", "local:what/is/first.md", "local:what/is/moved.md", "--expect", "0" * 64, expected=4)
    assert source.exists() and not destination.exists()
    run("mv", "local:what/is/first.md", "local:what/is/moved.md", "--expect", digest(source), "--dry-run")
    assert source.exists() and not destination.exists()
    destination.write_text("existing")
    run("mv", "local:what/is/first.md", "local:what/is/moved.md", "--expect", digest(source), expected=2)
    assert source.read_text() == first and destination.read_text() == "existing"
    destination.unlink()
    run("mv", "local:what/is/first.md", "local:what/is/moved.md", "--expect", digest(source))
    assert not source.exists() and destination.read_text() == first
    assert destination.samefile(alias) and destination.stat().st_ino == original_inode
    # Across-filesystem fallback preserves bytes and only removes source after copy.
    target = outside / "what/is/moved.md"
    run("mv", "local:what/is/moved.md", str(target), "--expect", digest(destination))
    assert target.read_text() == first and not destination.exists()
    assert alias.read_text() == first
    run("rm", str(target), "--expect", "0" * 64, expected=4)
    run("rm", str(target), "--expect", digest(target), "--dry-run")
    assert target.exists()
    run("rm", str(target), "--expect", digest(target))
    assert not target.exists() and alias.read_text() == first
    assert root.is_dir() and (outside / "what/is").is_dir()

    source.write_text(first)
    second = root / "what/is/second.md"
    second_body = "---\nstatus: brown\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nSecond answer.\n\nBlocker: pending evidence\n\nNext check: inspect source\n"
    second.write_text(second_body)
    output = root / "what/is/combined.md"
    args = ("combine", "local:what/is/first.md", "local:what/is/second.md", "-o", "local:what/is/combined.md")
    run(*args, "--dry-run")
    assert not output.exists()
    run(*args)
    text = output.read_text()
    assert text.count("---\n") == 2 and text.index("First answer") < text.index("Second answer")
    assert "Proof:" in text
    assert 'status: brown' in text
    assert "revised_at:" in text
    assert not source.exists() and not second.exists()
    assert "pending evidence" in text and "inspect source" in text
    source.write_text(first)
    second.write_text(second_body)
    run(*args, expected=2)
    assert source.read_text() == first and second.read_text() == second_body
    run(*args, "--expect", "0" * 64, expected=4)
    combined_alias = base / "combined-alias.md"
    os.link(output, combined_alias)
    # Replacement preserves destination hardlinks and rebuilds from current sources.
    output.write_text(text.replace("First answer.", "Caller-local stale answer."))
    run(*args, "--expect", digest(output))
    assert output.samefile(combined_alias)
    assert "Caller-local stale answer." not in output.read_text()
    assert "Proof:" in output.read_text()
    assert not source.exists() and not second.exists()
    source.write_text(first)
    second.write_text(second_body)
    reverse = root / "what/is/reversed.md"
    run("combine", "local:what/is/second.md", "local:what/is/first.md", "-o", str(reverse))
    assert reverse.read_text().index("Second answer") < reverse.read_text().index("First answer")
    assert not source.exists() and not second.exists()
    source.write_text(first)
    second.write_text(second_body)
    input_alias = root / "what/is/input-alias.md"
    os.link(source, input_alias)
    run("combine", str(source), str(second), str(input_alias), "-o", str(source), "--expect", digest(source))
    assert source.exists() and not second.exists() and not input_alias.exists()
    assert source.read_text().index("First answer") < source.read_text().index("Second answer")
    # A failed output write never removes inputs.
    saved_source = source.read_bytes()
    blocked = root / "what/is/blocked"
    blocked.mkdir()
    blocked.chmod(0o500)
    try:
        failure = run("combine", str(source), "-o", str(blocked / "failed.md"), expected=2)
        assert "cannot create destination leaf" in failure
    finally:
        blocked.chmod(0o700)
    assert source.read_bytes() == saved_source and not (blocked / "failed.md").exists()
    blocked.rmdir()
    # Concurrent source changes after destination save are retained.
    race_source = root / "what/is/racing.md"
    race_source.write_text("---\nstatus: green\n---\n\n" + ("w" * 59_999 + " ") * 500)
    changed_output = root / "what/is/changed.md"
    def mutate_source():
        deadline = time.monotonic() + 30
        while not changed_output.exists() and time.monotonic() < deadline:
            time.sleep(0.0002)
        race_source.write_text("concurrent update")
    mutator = threading.Thread(target=mutate_source)
    mutator.start()
    try:
        outcome = run("combine", str(race_source), "-o", str(changed_output), expected=4)
    finally:
        mutator.join()
    assert "input changed" in outcome and "destination saved" in outcome
    assert race_source.read_text() == "concurrent update" and changed_output.exists()
    race_source.unlink()
    changed_output.unlink()
    for command in (("rm", str(secret), "--expect", digest(secret)),
                    ("mv", str(secret), str(root / "fact.md"), "--expect", digest(secret)),
                    ("mv", str(source), str(private / "new.md"), "--expect", digest(source)),
                    ("combine", str(secret), "-o", str(root / "new.md")),
                    ("combine", str(source), "-o", str(private / "new.md"))):
        result = run(*command, expected=3)
        assert str(private) not in result and "private payload" not in result
    assert secret.read_text() == "private payload" and source.exists()
    # Escape/symlink destinations cannot be used to relocate a leaf.
    (root / "symlink").symlink_to(outside, target_is_directory=True)
    run("mv", str(source), "local:../escape.md", "--expect", digest(source), expected=2)
    run("mv", str(source), "local:symlink/fact.md", "--expect", digest(source), expected=2)
print("leaf maintenance integration checks passed")
