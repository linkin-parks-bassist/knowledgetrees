#!/usr/bin/env python3
"""kt grep, status, audit, and the reusable access-grant function; no models."""
import json
import os
import pty
import re
from pathlib import Path
import subprocess
import tempfile

REPOSITORY = Path(__file__).resolve().parents[1]
KT = REPOSITORY / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt grep status test ") as temporary:
        base = Path(temporary)
        global_root = base / "global"
        global_root.mkdir()
        private = base / "private-tree"
        (private / "how/to").mkdir(parents=True)
        (private / "how/to/hide.md").write_text("---\nstatus: green\n---\n\nSECRETWORD lives here.\n")
        config_path = base / "config.json"
        config_path.write_text(json.dumps({"roots": {
            "global": {"path": str(global_root), "access": "allow"},
            "vault": {"path": str(private), "access": "ask"}}, "projects": {}}))
        project = base / "project"
        (project / ".knowledge").mkdir(parents=True)
        env = {**os.environ, "KT_GLOBAL_ROOT": str(global_root), "KT_CONFIG": str(config_path),
               "KT_ACCESS_STATE_DIR": str(base / "state")}

        def kt(*arguments, expected=0, cwd=project):
            result = subprocess.run([str(KT), *arguments], cwd=cwd, env=env, text=True,
                                    capture_output=True)
            assert result.returncode == expected, (arguments, result.returncode, result.stdout, result.stderr)
            return result.stdout

        empty = base / "empty"
        empty.mkdir()
        kt("register", "empty-tree", str(empty))
        kt("status", "--root", "empty-tree", expected=3)
        kt("access", "empty-tree", "allow", "--scope", "project", "--confirm")
        for selector in ("empty-tree", str(empty)):
            text = kt("status", "--root", selector)
            assert "No readable nonempty leaves" in text and "green=0 yellow=0 brown=0" in text
            assert json.loads(kt("status", "--root", selector, "--json")) == {
                "counts": {"green": 0, "yellow": 0, "brown": 0}, "leaves": []}
        unknown = subprocess.run([KT, "status", "--root", "missing-tree"], cwd=project,
                                 env=env, capture_output=True, text=True)
        assert unknown.returncode == 2 and "unknown root label" in unknown.stderr
        (empty / "first.md").write_text("First answer.\n")
        assert kt("status", "--root", "empty-tree") == "green=1 yellow=0 brown=0\n"
        (empty / "first.md").unlink()
        kt("add", "how to bake bread", "Mix a.b flour.\nProof the dough.\nBake at 220C.\nCool. A.B done.\n")
        kt("add", "what is the sauce", "Tomato.\n", "--global")

        # grep: fixed string by default; regex metacharacters are literal.
        found = kt("grep", "a.b")
        assert "local:how/to/bake/bread.md:" in found and "Mix a.b flour." in found
        assert "A.B done." not in found, "case-sensitive by default"
        insensitive = kt("grep", "-i", "A.B")
        assert "Mix a.b flour." in insensitive and "A.B done." in insensitive
        assert kt("grep", "a.b", "-l").strip() == "local:how/to/bake/bread.md"
        assert "Mix a.b flour." in kt("grep", "-E", "Mix a.b"), "regex dot also matches the literal dot"
        regex = kt("grep", "-E", r"Bake at \d+C")
        assert "Bake at 220C." in regex
        assert "no_matches" in kt("grep", r"Bake at \d+C", expected=1), "fixed-string mode must not treat \\d as a class"
        assert kt("grep", "-E", "^Proof the").count("\n") == 1
        with_context = kt("grep", "-C", "1", "Proof the dough")
        assert re.search(r"bread\.md:\d+- Mix a\.b flour\.", with_context), with_context
        assert re.search(r"bread\.md:\d+: Proof the dough\.", with_context), with_context
        assert re.search(r"bread\.md:\d+- Bake at 220C\.", with_context), with_context
        # Adjacent hits share context, including across page boundaries.
        args = ["grep", "-E", "Mix|Proof|Bake|Cool", "-C", "1", "--local"]
        page = json.loads(kt(*args, "--offset=1", "--limit", "2", "--json"))
        assert (page["found"], page["offset"], page["printed"]) == (4, 1, 2)
        assert [m["hit"] for m in page["matches"]] == [False, True, True, False]
        text = kt(*args, "--offset", "1", "--limit", "2")
        assert ": Proof the dough." in text and ": Bake at 220C." in text
        assert "next offset: 3" in text
        assert "exhausted" in kt(*args, "--offset", "4")
        kt(*args, "--offset", "-1", expected=2)
        kt(*args, "--offset", "oops", expected=2)
        for mode, key in [([], "matches"), (["-l"], "files")]:
            query = ["grep", "-E", "Tomato|flour|dough", "--json", *mode]
            whole = json.loads(kt(*query))
            assert whole["found"] == (2 if mode else 3)
            pages = [json.loads(kt(*query, "--limit", "1", "--offset", str(i)))
                     for i in range(whole["found"])]
            assert [p[key][0] for p in pages] == whole[key]
        assert "global:what/is/the/sauce.md:" in kt("grep", "Tomato")
        # Select before counting or applying the limit, even for canonical paths.
        assert "no_matches" in kt("grep", "--local", "Tomato", expected=1)
        for selector in (["--global"], ["--root=global"], ["--root", str(global_root)]):
            scoped = json.loads(kt("grep", "-l", "-E", "Tomato|flour",
                                   "--limit", "1", "--json", *selector))
            assert scoped["found"] == scoped["printed"] == 1
            assert scoped["files"] == ["global:what/is/the/sauce.md"]
        kt("grep", "--local", "--global", "Tomato", expected=2)
        kt("grep", "--root", "unknown", "Tomato", expected=2)
        assert not kt("grep", "--root", "vault", "SECRETWORD", expected=3)
        # Scoping must happen before the global path match crowds out the local body match.
        assert "global:what/is/the/sauce.md" in kt("find", "the", "--limit", "1")
        assert "local:how/to/bake/bread.md" in kt("find", "the", "--limit", "1", "--local")
        for mode in (["the"], ["--browse"]):
            query = ["find", *mode, "--limit", "1"]
            assert "next offset: 1" in kt(*query)
            whole = json.loads(kt("find", *mode, "--json"))
            pages = [json.loads(kt(*query, "--json", f"--offset={i}"))
                     for i in range(whole["found"])]
            assert [p["results"][0] for p in pages] == whole["results"]
            for i, page in enumerate(pages):
                assert (page["offset"], page["printed"], page["found"]) == (i, 1, len(pages))
        assert "2. local:how/to/bake/bread.md" in kt("find", "the", "--offset", "1", "--pretty")
        exhausted = json.loads(kt("find", "the", "--local", "--offset", "1", "--json"))
        assert exhausted["found"] == 1 and exhausted["printed"] == 0 and exhausted["results"] == []
        missing = json.loads(kt("find", "absentword", "--json", "--offset", "3", expected=1))
        assert (missing["found"], missing["printed"], missing["offset"]) == (0, 0, 3)
        for invalid in ("-1", "oops"):
            kt("find", "the", "--offset", invalid, expected=2)
        for selector in (["--global"], ["--root=global"], ["--root", str(global_root)]):
            ranked = json.loads(kt("find", "the", "--limit", "1", "--json", *selector))
            assert [r["address"] for r in ranked["results"]] == ["global:what/is/the/sauce.md"]
        assert "global:" not in kt("find", "--local", "--browse")
        assert "global:" not in kt("find", "--local", "Tomato", expected=1)
        kt("find", "--local", "--global", "Tomato", expected=2)
        kt("find", "--root", "unknown", "Tomato", expected=2)
        assert not kt("find", "--root", "vault", "SECRETWORD", expected=3)
        long_line = project / ".knowledge/long.md"
        long_line.write_text("é" * 1999 + "boundary" + "文" * 3000 + " LateMarker42\n")
        assert "boundary" in kt("grep", "boundary")
        assert "LateMarker42" in kt("grep", "-i", "latemarker42")
        assert "LateMarker42" in kt("grep", "-E", r"LateMarker\d+$")
        assert kt("grep", "-l", "LateMarker42").strip() == "local:long.md"
        assert "no_matches" in kt("grep", "-E", "bo$", expected=1)
        long_line.unlink()
        limited = kt("grep", "-E", ".", "--limit", "2")
        assert limited.count("\n") == 3 and "showing 2 of" in limited
        assert "no_matches" in kt("grep", "zzznope", expected=1)
        assert "invalid regular expression" in subprocess.run(
            [str(KT), "grep", "-E", "("], cwd=project, env=env, text=True, capture_output=True).stderr
        kt("grep", "-E", "(", expected=2)
        kt("grep", "--limit", "0", "x", expected=2)
        assert "no_matches" in kt("grep", "--", "-flag", expected=1), "a leading dash needs -- and is otherwise a usage error"
        kt("add", "what is help token",
           "Short flag -h only.\nLong flag --help only.\nPretty flag --pretty only.\n")
        short_help = kt("grep", "--", "-h")
        assert "Short flag -h only." in short_help and "usage:" not in short_help
        long_help = kt("grep", "--", "--help")
        assert "Long flag --help only." in long_help and "usage:" not in long_help
        pretty_flag = kt("grep", "--", "--pretty")
        assert "Pretty flag --pretty only." in pretty_flag and "usage:" not in pretty_flag
        assert "usage: kt grep" in kt("grep", "-h")

        # Policy: an "ask" root is invisible to grep and status until approved.
        assert "SECRETWORD" not in kt("grep", "SECRETWORD", expected=1)
        assert "vault" not in kt("status") and "hide" not in kt("status")

        # status: everything proved is green; expired, brown, and unproved leaves are listed with reasons.
        kt("prove", "--local")
        kt("prove", "--global")
        assert kt("status").strip().splitlines()[-1].endswith("yellow=0 brown=0"), kt("status")
        kt("add", "what is fresh", "Brand new answer.\n")
        marked = project / ".knowledge/what/is/marked.md"
        marked.write_text("---\nstatus: yellow\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nAwaiting review.\n")
        kt("add", "what is stale", "Old answer.\n", "--expires-at", "2000-01-01T00:00:00+00:00")
        bad = project / ".knowledge/what/is/broken.md"
        bad.parent.mkdir(parents=True, exist_ok=True)
        bad.write_text("---\nstatus: brown\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nFalsified.\n")
        report = kt("status", "--local").splitlines()
        assert report[0].startswith("brown\tlocal:what/is/broken.md\t"), "brown sorts first"
        assert "priority-one incident" in report[0] and "report it to the user" in report[0]
        rows = {line.split("\t")[1]: line.split("\t") for line in report if "\t" in line}
        assert "local:what/is/fresh.md" not in rows, "a new leaf starts green"
        assert rows["local:what/is/marked.md"][0] == "yellow" and "marked yellow for re-verification" in rows["local:what/is/marked.md"][2]
        assert rows["local:what/is/stale.md"][0] == "yellow" and "expires_at=2000-01-01" in rows["local:what/is/stale.md"][2]
        assert report[-1].endswith("brown=1") and "yellow=2" in report[-1]
        assert "local:" not in kt("status", "--global")
        assert "global:" not in kt("status", "--local")
        kt("status", "--local", "--global", expected=2)
        before = {p: p.read_bytes() for p in (project / ".knowledge").rglob("*.md")}
        kt("status")
        assert before == {p: p.read_bytes() for p in (project / ".knowledge").rglob("*.md")}, "status is read-only"

        # audit: body-only structural signals are advisory and never alter lifecycle state.
        long = project / ".knowledge/what/is/long.md"
        long.write_text("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\n" + "word " * 1001)
        dated = project / ".knowledge/what/is/dated.md"
        dated.write_text("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\n"
                         "Current contract: 2026-09-30, 30 September 2026, 2026-10-01, 1 October 2026, 2026-11-01, 1 November 2026.\n")
        for count in range(1, 6):
            (dated.parent / f"few-{count}.md").write_text("2026-09-30 " * count)
        long.write_text(long.read_text() + "2026-09-30 " * 5)
        # The audit exempts the core operating-instruction leaves at these paths.
        canonical_paths = ("how/to/use/knowledgetrees.md", "how/to/use/kt.md")
        for root in (project / ".knowledge", global_root):
            for relative in canonical_paths:
                leaf = root / relative
                leaf.parent.mkdir(parents=True, exist_ok=True)
                leaf.write_text("---\nstatus: brown\n---\n\n" + "word " * 1001 + "2026-09-30 " * 6)
        lookalike = project / ".knowledge/other/how/to/use/knowledgetrees.md"
        lookalike.parent.mkdir(parents=True)
        lookalike.write_text("2026-09-30 " * 6)
        audit_before = {p: p.read_bytes() for p in (project / ".knowledge").rglob("*.md")}
        audit = kt("audit", "--local").splitlines()
        assert audit[1].startswith("quite-suspect\tlocal:what/is/dated.md\twords=")
        assert "dates=6" in audit[1] and "2026-09-30" in audit[1]
        assert audit[0].startswith("quite-suspect\tlocal:other/how/to/use/knowledgetrees.md")
        assert audit[2].startswith("suspect\tlocal:what/is/long.md\twords=1006\tdates=5")
        assert audit[-1].endswith("suspect=1 quite-suspect=2")
        boundary = long.with_name("boundary.md")
        source = ("a/b_c.md\t**\u00a0→\u2003`fn(x)`\n" * 125)
        assert len(source.split()) == 500
        boundary.write_text(source)
        assert "boundary.md" not in kt("audit", "--local")
        boundary.write_text(source + "![[what/is/long.md]]\n")
        assert "suspect\tlocal:what/is/boundary.md\twords=501\tdates=0" in kt("audit", "--local")
        boundary.unlink()
        assert "dated.md" not in kt("audit", "--global")
        assert kt("audit", "--global").strip() == "scanned=1 suspect=0 quite-suspect=0"
        assert not any(relative in "\n".join(audit) for relative in canonical_paths if relative != "how/to/use/knowledgetrees.md")
        assert "local:how/to/use/knowledgetrees.md" not in "\n".join(audit)
        assert "brown\tlocal:how/to/use/knowledgetrees.md" in kt("status", "--local")
        proof = subprocess.run([str(KT), "prove", "--local", "--no-stamp"],
                               cwd=project, env=env, text=True, capture_output=True)
        assert proof.returncode == 1 and "local:how/to/use/knowledgetrees.md" in proof.stderr
        kt("audit", "--local", "--global", expected=2)
        assert audit_before == {p: p.read_bytes() for p in (project / ".knowledge").rglob("*.md")}, "audit is read-only"

        # A confirmed decision persists; without --confirm the CLI grants nothing.
        kt("access", str(private), "allow", "--scope", "project", expected=3)
        assert kt("grants", str(private)).split("\t")[1] == "ask"
        master, slave = pty.openpty()
        try:
            # A terminal with no input must never block, even for policy changes.
            for args in (("access", str(private), "allow"), ("actor", "fixture", "allow"),
                         ("permissions", "--reset"), ("access", str(private), "allow", "--confirm")):
                result = subprocess.run([str(KT), *args], cwd=project, env=env, stdin=slave,
                                        capture_output=True, text=True, timeout=5)
                assert result.returncode == (0 if "--confirm" in args else 3), result
                assert "[y/N]" not in result.stdout and "\x1b" not in result.stdout
        finally:
            os.close(slave)
            os.close(master)
        assert kt("grants", str(private)).split("\t")[1] == "allow"
        assert "SECRETWORD lives here." in kt("grep", "SECRETWORD"), "an approved root becomes searchable"
        assert "no_matches" in kt("grep", "SECRETWORD", cwd=base, expected=1), "the grant is scoped to the project directory"
    print("grep/status checks passed")


if __name__ == "__main__":
    main()
