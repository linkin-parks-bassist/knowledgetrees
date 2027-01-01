#!/usr/bin/env python3
"""Root privacy, persistent grants, session isolation, and add-time registration."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "tools/kt"


def check_owner_matching(base):
    """Check root ownership: deny at any ancestor wins, then the longest allow."""
    parent = base / "owners"
    private = parent / "private"
    allowed = private / "allowed"
    open_allowed = base / "open-allowed"
    sibling = base / "owners-suffix"
    loose = base / "loose"
    for directory in (allowed, open_allowed, sibling, loose):
        directory.mkdir(parents=True)
    for relative in (parent / "leaf.md", private / "leaf.md", allowed / "leaf.md",
                     open_allowed / "leaf.md", sibling / "leaf.md",
                     loose / "leaf.md", parent / "private-suffix/leaf.md"):
        relative.parent.mkdir(parents=True, exist_ok=True)
        relative.write_text("fixture\n")
    registry = base / "owners.json"
    registry.write_text(json.dumps({"roots": {
        "parent": {"path": str(parent), "access": "allow"},
        "private": {"path": str(private), "access": "deny"},
        "allowed": {"path": str(allowed), "access": "allow"},
        "open-allowed": {"path": str(open_allowed), "access": "allow"},
        "sibling": {"path": str(sibling), "access": "ask"}}}))
    environment = {**os.environ, "KT_CONFIG": str(registry), "KT_GLOBAL_ROOT": str(base / "global")}

    def access(candidate):
        result = subprocess.run([str(SCRIPT), "open", str(candidate)], cwd=base,
                                env=environment, capture_output=True, text=True)
        return result.returncode, result.stderr

    # The longest registered root owns a path ("private-suffix" stays under the
    # allow), except that a deny anywhere above it wins.
    for candidate, code, reason in (
            (parent / "leaf.md", 0, None),
            (private / "leaf.md", 3, "is denied"),
            (allowed / "leaf.md", 3, "is denied"),
            (sibling / "leaf.md", 3, "requires approval"),
            (loose / "leaf.md", 2, "outside configured knowledge roots"),
            (parent / "private-suffix/leaf.md", 0, None),
            (open_allowed / "leaf.md", 0, None)):
        actual, stderr = access(candidate)
        assert actual == code, (candidate, actual, stderr)
        if reason is not None:
            assert reason in stderr, (candidate, stderr)
    code, stderr = access("parent:privat/leaf.md")
    assert code == 2 and "private/leaf.md" not in stderr, stderr
    code, stderr = access("private:lefa.md")
    assert code == 3 and "Did you mean" not in stderr, stderr
    # A query-local view still resolves links on each check: no stale grant may
    # survive retargeting a previously allowed path into a denied subtree.
    link = parent / "link"
    link.symlink_to(private, target_is_directory=True)
    assert access(link / "leaf.md")[0] == 3
    link.unlink()
    link.symlink_to(open_allowed, target_is_directory=True)
    assert access(link / "leaf.md")[0] == 0
    link.unlink()
    link.symlink_to(private, target_is_directory=True)
    assert access(link / "leaf.md")[0] == 3


def main():
    with tempfile.TemporaryDirectory(prefix="kt privacy ") as temporary:
        base = Path(temporary)
        check_owner_matching(base)
        project = base / "project-a"
        other = base / "project-b"
        global_root = base / "global"
        shared = base / "shared"
        for directory in (project, other):
            (directory / ".knowledge/where/am").mkdir(parents=True)
            (directory / ".knowledge/where/am/i.md").write_text("Local orientation")
        for root in (global_root, shared):
            (root / "where/is").mkdir(parents=True)
            (root / "where/is/private.md").write_text("secretneedle confidential payload")
        (project / ".knowledge/what/is").mkdir(parents=True)
        (project / ".knowledge/what/is/local.md").write_text("Public local answer")
        config = base / "roots.json"
        environment = {"KT_CONFIG": str(config), "KT_GLOBAL_ROOT": str(global_root),
                       "KT_ACCESS_STATE_DIR": str(base / "state")}
        previous = Path.cwd()
        try:
            os.chdir(project)
            with patch.dict(os.environ, environment):
                def run(*arguments, cwd=project, expected=0):
                    result = subprocess.run([str(SCRIPT), *arguments], cwd=cwd,
                                            text=True, capture_output=True)
                    assert result.returncode == expected, (arguments, result.stdout, result.stderr)
                    return result.stdout + result.stderr

                def decision(root, value, scope="project", subdirectories=False):
                    arguments = ["access", str(root), value, "--scope", scope]
                    if subdirectories:
                        arguments.append("--subdirectories")
                    assert "[y/N]" not in run(*arguments, "--confirm")

                assert "Public local answer" in run("what is local")
                assert "confidential payload" not in run("find", "secretneedle", expected=1)
                assert str(global_root / "where") not in run("roots")
                for arguments in (("open", "global:where/is/private.md"),
                                  ("open", str(global_root / "where/is/private.md")),
                                  ("prove", "--root", str(global_root))):
                    output = run(*arguments, expected=3)
                    assert "confidential payload" not in output
                before = config.read_bytes() if config.exists() else None
                run("access", "global", "allow", expected=3)
                assert (config.read_bytes() if config.exists() else None) == before
                # Persistent project grant survives new processes and narrows to descendants.
                decision("global", "allow")
                assert "confidential payload" in run("open", "global:where/is/private.md")
                assert "confidential payload" not in run("find", "secretneedle", cwd=other, expected=1)
                nested = project / "src"
                nested.mkdir()
                run("open", "global:where/is/private.md", cwd=nested, expected=3)
                decision("global", "allow", subdirectories=True)
                assert "confidential payload" in run("open", "global:where/is/private.md", cwd=nested)
                decision("global", "reset")
                run("open", "global:where/is/private.md", expected=3)
                # Session grants follow the session across directories.
                os.environ["KT_SESSION_ID"] = "session-one"
                decision("global", "allow", "session")
                # A view shares the read-only store handle, not decisions.
                assert str(global_root) in run("roots")
                run("open", "global:where/is/private.md")
                with patch.dict(os.environ, {"KT_SESSION_ID": "session-two"}):
                    assert str(global_root) not in run("roots")
                    run("open", "global:where/is/private.md", expected=3)
                run("open", "global:where/is/private.md", cwd=other)
                decision("global", "reset", "session")
                del os.environ["KT_SESSION_ID"]
                assert str(global_root) not in run("roots")
                # Always-allow and root-level deny persist independently of project/session grants.
                decision("global", "allow", "all")
                run("open", "global:where/is/private.md", cwd=other)
                decision("global", "deny", "all")
                run("open", "global:where/is/private.md", expected=3)
                decision("global", "reset", "all")
                run("open", "global:where/is/private.md", expected=3)
                # Merely being inside a registered private tree cannot grant its entire ancestor scope.
                child_directory = global_root / "subdir"
                child_directory.mkdir()
                run("open", "global:where/is/private.md", cwd=child_directory, expected=3)
                # Adding to an unfamiliar wider tree registers it as private, without writing a leaf.
                run("add", "what is registration", "New content", "--root", str(shared), expected=3)
                registry = json.loads(config.read_text())
                label = next(name for name, spec in registry["roots"].items() if spec.get("path") == str(shared))
                assert registry["roots"][label]["access"] == "ask"
                assert not (shared / "what/is/registration.md").exists()
                assert "confidential payload" not in config.read_text()
                assert "confidential payload" not in run("find", "secretneedle", expected=1)
                decision(label, "allow")
                run("add", "what is registration", "New content", "--root", str(shared))
                assert "New content" in run("open", label + ":what/is/registration.md")
                run("open", label + ":what/is/registration.md", cwd=other, expected=3)
                # No implicit parent discovery, even with a parent orientation on disk.
                run("open", "project:what/is/local.md", cwd=nested, expected=2)
                # A restricted registered subtree cannot leak through an allowed ancestor tree.
                child = project / ".knowledge/private"
                child.mkdir()
                (child / "hidden.md").write_text("nestedsecret must not leak")
                run("register", "restricted-child", str(child))
                assert "must not leak" not in run("find", "nestedsecret", expected=1)
                assert "hidden" not in run("dict").strip().split(", ")
                run("dict", "restricted-child", expected=3)
                run("open", "project:private/hidden.md", expected=3)
                run("open", str(child / "hidden.md"), expected=3)
                # Denying an ancestor root also denies registered children.
                decision("restricted-child", "allow", "all")
                decision(str(project / ".knowledge"), "deny", "all")
                run("open", str(child / "hidden.md"), expected=3)
                # A chosen name replaces the automatic hash name that init
                # registered, so the documented `NAME:` qualifier works and
                # the stored policy moves with the entry.
                named = base / "named-tree"
                named.mkdir()
                run("init", "Named tree orientation.", cwd=named)
                registry = json.loads(config.read_text())
                auto = next(name for name, spec in registry["roots"].items()
                            if spec.get("path") == str(named / ".knowledge"))
                assert auto.startswith("root-")
                decision(auto, "allow", "all")
                assert run("register", "named", str(named / ".knowledge")).strip() == ""
                registry = json.loads(config.read_text())
                assert "named" in registry["roots"] and auto not in registry["roots"]
                assert registry["roots"]["named"]["access"] == "allow"
                assert "Named tree orientation." in run("open", "named:where/am/i.md", cwd=other)
                # Re-registering with the same name is a silent no-op.
                assert run("register", "named", str(named / ".knowledge")).strip() == ""
                assert json.loads(config.read_text())["roots"]["named"]["access"] == "allow"
                # A name held by another path is refused with a clear reason;
                # reserved and malformed names too.
                second = base / "second-tree"
                (second / ".knowledge").mkdir(parents=True)
                assert "different path" in run("register", "named", str(second / ".knowledge"), expected=2)
                assert "lowercase" in run("register", "global", str(second / ".knowledge"), expected=2)
                assert "lowercase" in run("register", "Bad Name", str(second / ".knowledge"), expected=2)
                assert run("register", "second", str(second / ".knowledge")).strip() == ""
                assert json.loads(config.read_text())["roots"]["second"]["access"] == "ask"
                # Malformed policy fails closed and never emits knowledge.
                config.write_text('{"roots":{"global":{"access":"oops"}}}')
                assert "confidential payload" not in run("find", "secretneedle", expected=2)
        finally:
            os.chdir(previous)
    print("root access integration checks passed")


if __name__ == "__main__":
    main()
