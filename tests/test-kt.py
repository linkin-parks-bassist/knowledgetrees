#!/usr/bin/env python3
"""CLI checks using isolated knowledge roots."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

SCRIPT = Path(__file__).resolve().parents[1] / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt test ") as directory:
        base = Path(directory)
        home = base / "home"
        project = home / "project space"
        local = project / ".knowledge"
        global_root = home / ".knowledge"
        for root in (local, global_root):
            (root / "where/am").mkdir(parents=True)
            (root / "where/am/i.md").write_text("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nTest orientation.\n")
            (root / "how/to/add/knowledge").mkdir(parents=True)
        leaf = "how/to/add/knowledge/leaves.md"
        content = "---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nMaintain answers immediately.\n"
        (global_root / leaf).write_text(content)
        (local / leaf).write_text(content.replace("Maintain answers", "Project: answer"))
        (global_root / "bad.md").write_text("---\nstatus: brown\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nLeaves are bad.\n")
        (global_root / "where/is").mkdir(parents=True)
        (global_root / "where/is/compiler.md").write_text("---\nstatus: green\nrevised_at: '2026-09-12T12:00:00+00:00'\n---\n\nThe compiler is installed here.\n")
        (global_root / "where/is/gpu.md").write_text("GPU location: violet accelerator.\n")
        (global_root / "how/to/explain").mkdir(parents=True)
        (global_root / "how/to/explain/compiler.md").write_text("A compiler translates code.\n")
        (global_root / "how/to/explain/violet.md").write_text("Unrelated procedure mentions violet accelerator.\n")
        (global_root / "how/to/explain/empty-topic").mkdir()
        (global_root / "how/to/recover.md").write_text("Recover with amber diagnostics.\n")
        (global_root / "how/to/obtain").mkdir(parents=True)
        (global_root / "how/to/obtain/sudo-authorization.md").write_text("Use the approved procedure.\n")
        (global_root / "what/about").mkdir(parents=True)
        (global_root / "what/about/from.md").write_text("Dictionary stop-word fixture.\n")
        (global_root / "what/is").mkdir(parents=True, exist_ok=True)
        (global_root / "what/is/2026.md").write_text("Numeric dictionary fixture.\n")
        (global_root / ".tools").mkdir()
        nested = project / "sub/folder"
        nested.mkdir(parents=True)
        config = base / "config.json"
        config.write_text(json.dumps({"roots": {"global": {"path": str(global_root), "access": "allow"}}}))
        env = {**os.environ, "HOME": str(home), "KT_CONFIG": str(config),
               "KT_GLOBAL_ROOT": str(global_root), "NO_COLOR": "1"}


        def run(*args, expected=0, cwd=project):
            result = subprocess.run([str(SCRIPT), *args], cwd=cwd,
                                    env=env, text=True, capture_output=True)
            assert result.returncode == expected, (result.stdout, result.stderr)
            assert "\033[" not in result.stdout
            assert not result.stdout or result.stdout.endswith("\n"), (args, result.stdout)
            assert not result.stderr or result.stderr.endswith("\n"), (args, result.stderr)
            return result.stdout

        def miss(address):
            result = subprocess.run([str(SCRIPT), "open", address], cwd=project,
                                    env=env, text=True, capture_output=True)
            assert result.returncode == 2 and not result.stdout, result
            assert "no such leaf" in result.stderr and "Revision:" not in result.stderr
            return result.stderr

        for typo in ("leavesx", "leave", "leavesz.md", "leavse.md", "Leaves"):
            hint = miss("local:how/to/add/knowledge/" + typo)
            assert "local:" + leaf in hint and "global:" not in hint, hint
        hint = miss("how/to/adc/knowledge/leaves.md")
        assert "local:" + leaf in hint and "global:" + leaf in hint, hint
        assert "Did you mean" not in miss("local:where/is/compielr.md")
        assert "Did you mean" not in miss("global:unrelated.md")
        for suffix in "abcd":
            (local / f"near{suffix}.md").write_text("Unopened.\n")
        hint = miss("local:near.md")
        assert hint.count("local:near") == 3 and "local:neard.md" not in hint, hint
        for suffix in "abcd":
            (local / f"near{suffix}.md").unlink()

        result = run("add", "How to do the thing?", "Do it carefully.")
        captured = local / "how/to/do/the/thing.md"
        assert result == "" and captured.is_file()
        saved = captured.read_text()
        assert 'status: green' in saved and 'revised_at:' in saved
        assert "Proof:" not in saved
        assert run("how to do the thing") == saved
        run("add", "how to do the thing", "overwrite", expected=2)
        assert captured.read_text() == saved
        run("add", "why is repetition repetition useful", "Repetition.", "--global")
        assert (global_root / "why/is/repetition/repetition/useful.md").is_file()
        run("add", "where is multi-word tooling", "Here.", "--root", str(global_root))
        explicit = (global_root / "where/is/multi-word/tooling.md").read_text()
        assert 'revised_at:' in explicit and str(base) not in explicit
        preview = run("add", "when to preview", "Preview first.", "--dry-run")
        assert 'status: green' in preview and not (local / "when").exists()
        run("add", "where is mystery", "Not established.", "--unresolved", expected=2)
        run("add", "where is mystery", "Not established.", "--unresolved",
            "--blocker", "missing evidence", "--next-check", "inspect configuration")
        unresolved = (local / "where/is/mystery.md").read_text()
        assert 'status: green' in unresolved and 'Blocker: missing evidence' in unresolved and 'Next check: inspect configuration' in unresolved
        for unsafe in ("../escape", "where/is/escape", "where_is_escape", "---", "bad\nquestion"):
            run("add", unsafe, "No.", expected=2)
        run("add", "what is empty", "   ", expected=2)
        run("add", "what is nested metadata", "---\nstatus: verified\n---\nNo.", expected=2)
        (local / "evil").symlink_to(global_root, target_is_directory=True)
        run("add", "evil escape", "No.", expected=2)
        assert not (global_root / "escape.md").exists()
        piped = subprocess.run([str(SCRIPT), "add", "how to pipe", "-"],
                               cwd=project, env=env, input="Multiline\nanswer.\n", text=True, capture_output=True)
        assert piped.returncode == 0, piped.stderr
        assert (local / "how/to/pipe.md").read_text().endswith("Multiline\nanswer.\n")
        run("add", "--local", "--", "what is literal help", "--help")
        literal_help = run("open", "--raw", "local:what/is/literal/help.md")
        assert literal_help.endswith("\n--help\n") and "usage:" not in literal_help
        not_help = subprocess.run([str(SCRIPT), "open", "--", "--help"], cwd=project, env=env,
                                  text=True, capture_output=True)
        assert not_help.returncode == 2 and "no such leaf" in not_help.stderr \
            and "usage:" not in not_help.stdout, (not_help.stdout, not_help.stderr)
        result = run("find", "how to add knowledge leaves")
        assert result.index("local:" + leaf) < result.index("global:" + leaf)
        assert "\tgreen\t" in result
        assert "\tbrown\t" in run("find", "leaves")
        dictionary = run("dict").strip().split(", ")
        assert dictionary == sorted(set(dictionary), key=lambda value: (value.casefold(), value))
        assert {"obtain", "sudo-authorization"}.issubset(dictionary)
        assert "explain" in dictionary and "knowledge" not in dictionary
        assert "add" not in dictionary, "segments above the final two path positions are excluded"
        assert not {"a", "to", "how", "when", "what", "where"}.intersection(dictionary)
        assert not {"about", "from", "knowledge", "tree", "leaf", "root", "2026"}.intersection(dictionary)
        assert all(len(segment) > 2 for segment in dictionary)
        assert dictionary.count("obtain") == 1 and "sudo-authorization.md" not in dictionary
        local_dictionary = run("dict", "local").strip().split(", ")
        assert "sudo-authorization" not in local_dictionary
        assert run("dict", str(global_root)) == run("dict", "global")
        assert run("dict", "local", "global") == run("dict")
        assert run("dict", "unknown-root", expected=2) == ""
        compact = run("find", "leaves")
        pretty = run("find", "leaves", "--pretty")
        assert len(compact) < len(pretty)
        compact_paths = [line.split("\t")[0] for line in compact.splitlines()[1:]]
        pretty_paths = [line.split()[1] for line in pretty.splitlines() if line[:1].isdigit() and ". " in line]
        assert compact_paths == pretty_paths, (compact_paths, pretty_paths)
        assert run("--pretty", "find", "leaves") == pretty
        assert "Read complete leaf:" not in compact and "Read complete leaf:" in pretty
        long_leaf = local / "what/is/longexcerpt.md"
        long_leaf.parent.mkdir(parents=True, exist_ok=True)
        long_body = "longexcerpt " + "useful context " * 1000
        long_leaf.write_text(long_body)
        long_result = run("find", "longexcerpt")
        assert len(long_result) < 400, "default search must not dump a long paragraph"
        late = local / "what/is/preview.md"
        late.write_text("Where is the answer?\n\n" + "界" * 201 + "LateNeedle" + "é" * 200)
        preview = run("find", "where is lateneedle").splitlines()[1].split("\t")[-1]
        assert "LateNeedle" in preview and len(preview.encode()) <= 160, preview
        assert preview.startswith("… ") and preview.endswith(" …")
        assert json.loads(run("find", "lateneedle", "--json"))["results"][0]["excerpt"] == preview
        assert "LateNeedle" in run("where", "is", "lateneedle")
        late.unlink()
        assert run("open", "project:what/is/longexcerpt.md") == long_body + "\n"
        assert run("what", "is", "longexcerpt") == long_body + "\n"
        for arguments in (("open", "local:what/is/longexcerpt.md"), ("what", "is", "longexcerpt")):
            read = subprocess.run([str(SCRIPT), *arguments], cwd=project, env=env, text=True, capture_output=True)
            import hashlib
            assert read.returncode == 0 and read.stdout == long_body + "\n"
            assert "Revision: " + hashlib.sha256(long_body.encode()).hexdigest() in read.stderr

        for question in ("does a proof verify a leaf", "is a tree authorization"):
            run("add", question, "No. The answer needs independent evidence.")
            assert run(*question.split()) == run("open", "local:" + question.replace(" ", "/") + ".md")
            assert run(*question.split(), "--pretty") == run(*question.split())
        assert "branch=does" in run("does", "_")

        assert run("how", "to", "add", "knowledge", "leaves", "--pretty") == run("how", "to", "add", "knowledge", "leaves")

        # Question lookup selects its tree before walking, exactly like find and grep.
        local_leaves_text = (local / leaf).read_text()
        assert run("how to add knowledge leaves") == local_leaves_text
        assert run("how to add knowledge leaves", "--local") == local_leaves_text
        assert run("how to add knowledge leaves", "--global") == content
        assert run("how to add knowledge leaves", "--root", str(global_root)) == content
        assert run("how to do the thing", "--local") == captured.read_text()
        scoped_miss = run("how to do the thing", "--global", expected=1)
        assert "local:" not in scoped_miss, "a scoped miss says nothing about other roots"
        scoped_listing = run("how to _", "--global")
        assert "global:" in scoped_listing and "local:" not in scoped_listing
        assert "select only one of" in subprocess.run(
            [str(SCRIPT), "how to add knowledge leaves", "--local", "--global"],
            cwd=project, env=env, text=True,
            capture_output=True).stderr
        bad_root = subprocess.run([str(SCRIPT), "how to add knowledge leaves",
                                   "--root", "nope"], cwd=project, env=env,
                                  text=True, capture_output=True)
        assert bad_root.returncode == 2 and not bad_root.stdout, bad_root.stdout
        scoped_run = subprocess.run([str(SCRIPT), "how to add knowledge leaves", "--root",
                                     str(global_root)], cwd=project, env=env,
                                    text=True, capture_output=True)
        assert scoped_run.returncode == 0 \
            and "unrecognized arguments" not in scoped_run.stderr, scoped_run.stderr
        lookup_help = run("help", "lookup")
        assert "[--local | --global | --root ROOT]" in lookup_help
        assert run("question", "-h") == lookup_help == run("ask", "--help")

        batch = [local / f"ranktest{i}.md" for i in range(5)]
        for path in batch:
            path.write_text("fennelmarker basilmarker")
        query = ["fennelmarker", "basilmarker", "absentmarker"]
        for command in (("find",), ("where", "is")):
            assert "matches=3/5 adequate=0" in run(*command, *query, expected=1)
            assert "matches=5/5 adequate=5" in run(*command, *query, "--min-coverage", "0.6", "--limit", "5")
        for offset, count in [(0, 3), (3, 2), (9, 0)]:
            page = json.loads(run("find", *query, "--json", "--offset", str(offset), expected=1))
            assert page["found"] == 5 and page["adequate"] == 0
            assert page["printed"] == len(page["results"]) == count
            assert page["truncated"] == (offset == 0)
            assert all(item["weak"] for item in page["results"])
        for path in batch:
            path.unlink()

        weak = run("find", "compiler", "unfindablezzz", expected=1)
        assert "adequate=0" in weak and " weak\t" in weak
        assert "compiler.md" in weak
        assert "coverage=50%" in run("find", "compiler", "unfindablezzz", "--min-coverage", "0.5")
        run("find", "compiler", "--min-coverage", "0", expected=2)
        assert "adequate=0" in run("where", "is", "compiler", "unfindablezzz", expected=1)
        assert run("where", "is", "compiler") == (global_root / "where/is/compiler.md").read_text()
        assert run("where is compiler") == (global_root / "where/is/compiler.md").read_text()
        scoped = run("where", "is", "violet")
        assert "branch=where/is" in scoped
        assert "global:where/is/gpu.md" in scoped and "how/to/" not in scoped
        listed = run("how", "to", "_", "--limit", "100")
        assert "global:how/to/" in listed and "global:where/is/" not in listed
        widened = run("how", "to", "explain", "empty-topic", "amber")
        assert "branch=how/to" in widened and "global:how/to/recover.md" in widened
        assert "where/is" not in widened
        assert "no_matches" in run("where", "is", "unfindablezzz", expected=1)
        run("how", "_", "to", expected=2)
        assert "no_matches" in run("find", "zzzzunfindable", expected=1)
        # A bare topic that is neither a command nor a question is searched, not rejected
        # with an argparse usage dump that looks like a broken tool.
        bare = subprocess.run([str(SCRIPT), "knowledge", "leaves"], cwd=project, env=env,
                              text=True, capture_output=True)
        assert bare.returncode == 0 and "matches=" in bare.stdout, (bare.stdout, bare.stderr)
        assert "not a command" in bare.stderr and "kt find" in bare.stderr
        typo = subprocess.run([str(SCRIPT), "proof"], cwd=project, env=env,
                              text=True, capture_output=True)
        assert typo.returncode == 2 and "Did you mean" in typo.stderr and "'prove'" in typo.stderr, typo.stderr
        undo_typo = subprocess.run([str(SCRIPT), "und"], cwd=project, env=env,
                                   text=True, capture_output=True)
        assert undo_typo.returncode == 2 and "'undo'" in undo_typo.stderr, undo_typo.stderr
        help_text = run("--help")
        assert "undo" in help_text and "help" in help_text
        assert run("help") == help_text
        assert run("help", "rewrite") == run("rewrite", "--help")
        rewrite_help = run("help", "rewrite")
        assert all(option in rewrite_help for option in
                   ("--expires-at", "--expires-every", "--no-expiry",
                    "--verifiable", "--no-verifiable"))
        add_help = run("help", "add")
        assert all(option in add_help for option in
                   ("--blocker", "--next-check", "--expires-at", "--json"))
        assert run("help", "read") == run("open", "--help")
        unknown_help = subprocess.run([str(SCRIPT), "help", "rewrit"], cwd=project, env=env,
                                      text=True, capture_output=True)
        assert unknown_help.returncode == 2 and "unknown command" in unknown_help.stderr \
            and "'rewrite'" in unknown_help.stderr, unknown_help.stderr
        assert run("open", "global:" + leaf) == content
        assert run("open", leaf).startswith("---")
        assert "Project: answer" in run("open", "project:" + leaf)
        run("open", "project:../../outside.md", expected=2)
        assert run("open", str(global_root / leaf)) == content
        assert str(local) in run("roots") and str(global_root) in run("roots")
        assert "Test orientation." in run()
        # A long first word forces a byte cutoff rather than a word break.
        orientation = local / "where/am/i.md"
        original = orientation.read_text()
        orientation.write_text("x" + "界" * 240)
        for options, width in [((), 240), (("--pretty",), 600)]:
            assert "x" + "界" * ((width - 1) // 3) + " …" in run(*options)
        orientation.write_text(original)
        assert str(local) in run("roots", cwd=local)
        global_only = run("roots", cwd=base)
        assert str(global_root) in global_only and "local\tallow\t" not in global_only
        procedure = global_root / "how/to/use/knowledgetrees.md"
        procedure.parent.mkdir(parents=True, exist_ok=True)
        procedure.write_text("Test canonical procedure.\n")
        initialized = run("info")
        labels = ["=== global:how/to/use/knowledgetrees.md ===",
                  "=== local:where/am/i.md ===",
                  "=== kt dict ===", "=== kt prove --local ==="]
        assert all(label in initialized for label in labels)
        assert [initialized.index(label) for label in labels] == sorted(
            initialized.index(label) for label in labels)
        assert initialized.index("Test canonical procedure.") < initialized.index("Test orientation.")
        assert "Test specification." not in initialized
        assert "Proofs: " in initialized and "failed ·" in initialized and "brown" in initialized
        unproved = run("info", "--no-prove")
        assert "=== kt dict ===" in unproved and "=== kt prove" not in unproved
        assert "Proofs: " not in unproved
        ancestor = project / "ancestor"
        descendant = ancestor / "child/grandchild"
        ancestor_root = ancestor / ".knowledge"
        (ancestor_root / "where/am").mkdir(parents=True)
        (ancestor_root / "where/am/i.md").write_text("Ancestor orientation.\n")
        descendant_root = descendant / ".knowledge"
        (descendant_root / "where/am").mkdir(parents=True)
        (descendant_root / "where/am/i.md").write_text("Descendant orientation.\n")
        config_value = json.loads(config.read_text())
        config_value["roots"]["ancestor"] = {"path": str(ancestor_root), "access": "allow"}
        config.write_text(json.dumps(config_value))
        descended = run("info", cwd=descendant)
        global_heading = "=== global:where/am/i.md ==="
        ancestor_heading = f"=== {ancestor_root}:where/am/i.md ==="
        local_heading = "=== local:where/am/i.md ==="
        assert all(heading in descended for heading in
                   (global_heading, ancestor_heading, local_heading))
        assert descended.index(global_heading) < descended.index(ancestor_heading) < descended.index(local_heading)
        assert "Ancestor orientation." in descended and "Descendant orientation." in descended
        config_value["roots"]["ancestor"]["access"] = "ask"
        config.write_text(json.dumps(config_value))
        restricted = run("info", cwd=descendant)
        assert ancestor_heading not in restricted and "Ancestor orientation." not in restricted
        assert global_heading in restricted and local_heading in restricted
        fallback = run("info", cwd=base, expected=1)  # the fixture's global root holds one brown leaf
        assert "=== kt note: no accessible ancestor .knowledge orientation" in fallback
        assert "=== local:where/am/i.md ===" not in fallback
        assert "Test canonical procedure." in fallback and "=== kt prove --global ===" in fallback
        assert "Proofs: " in fallback and "failed ·" in fallback and "brown" in fallback
        bare = base / "bare-root"
        (bare / ".knowledge").mkdir(parents=True)
        partial = run("info", cwd=bare)
        assert "has no where/am/i.md" in partial and "=== kt prove --local ===" in partial
        assert "Proofs: " in partial and "failed ·" in partial and "brown" in partial
        fresh = base / "fresh"
        fresh.mkdir()
        assert run("init", "A new orientation.\n", cwd=fresh) == ""
        registered = json.loads(config.read_text())["roots"]
        assert any(spec == {"path": str((fresh / ".knowledge").resolve()), "access": "ask"}
                   for spec in registered.values()), "init must register without granting"
        assert (fresh / ".knowledge/where/am/i.md").read_text() == "A new orientation.\n"
        assert all((fresh / ".knowledge" / branch).is_dir() for branch in
                   ("how", "what", "where", "why", "does", "is"))
        assert not any((fresh / ".knowledge" / leaf).exists() for leaf in
                       ("what/is/the/spec.md", "what/is/the/plan.md"))
        run("init", cwd=fresh, expected=2)
        assert json.loads(config.read_text())["roots"] == registered, "refused init must not change registration"
        assert (fresh / ".knowledge/where/am/i.md").read_text() == "A new orientation.\n"
        empty = base / "empty"
        empty.mkdir()
        run("init", cwd=empty)
        assert (empty / ".knowledge/where/am/i.md").read_bytes() == b""
        project_root = base / "project-init"
        project_root.mkdir()
        run("init", "--project", "Project orientation.", cwd=project_root)
        assert (project_root / ".knowledge/where/am/i.md").read_text() == "Project orientation."
        assert all((project_root / ".knowledge" / leaf).read_bytes() == b"" for leaf in
                   ("what/is/the/spec.md", "what/is/the/plan.md"))
        assert sorted(str(leaf.relative_to(project_root / ".knowledge")) for leaf in (project_root / ".knowledge").rglob("*.md")) == [
            "what/is/the/plan.md", "what/is/the/spec.md", "where/am/i.md"]
        assert "--project" in run("init", "--help", cwd=base)
        malformed = base / "malformed registry"
        malformed.mkdir()
        broken_config = malformed / "access.json"
        broken_config.write_text("{broken")
        refused = subprocess.run([str(SCRIPT), "init"], cwd=malformed,
                                 env={**env, "KT_CONFIG": str(broken_config)}, text=True, capture_output=True)
        assert refused.returncode != 0 and not (malformed / ".knowledge").exists(), \
            "init must validate the registry before creating a tree it cannot register"
        run("proof", expected=2)
        proof_report = run("prove", "--no-stamp", "leaves")
        assert "Leaves: 2 total" in proof_report and "Proofs: 0 total" in proof_report
        assert "Leaves: 1 total · 1 green · 0 yellow · 0 brown" in run("prove", "--local", "--no-stamp", "leaves")
        assert "Leaves: 1 total · 1 green · 0 yellow · 0 brown" in run("prove", "--global", "--no-stamp", "leaves")
        assert "0 brown" in run("prove", str(project), "--no-stamp")
        assert "Leaves: 1 total · 1 green · 0 yellow · 0 brown" in run("prove", "--root", str(global_root), "--no-stamp", "leaves")
        assert "--timeout" in run("prove", "--help")
        assert "--local" in run("prove", "--help")
        global_failure = global_root / "what/is/global-proof.md"
        global_failure.parent.mkdir(parents=True, exist_ok=True)
        global_failure.write_text("Failing global proof.\n\nProof:\n\n```bash\nfalse\n```\n")
        proof_report = run("prove", "--local", "--no-stamp", "global-proof")
        assert "Leaves: 0 total" in proof_report and "Proofs: 0 total" in proof_report
        run("prove", "--global", "--no-stamp", "global-proof", expected=1)
        run("prove", "--no-stamp", "global-proof", expected=1)
        global_failure.unlink()
        proof = local / "what/is/proven.md"
        proof.parent.mkdir(parents=True, exist_ok=True)
        proof.write_text("Passing.\n\nProof:\n\n```bash\ntest 1 -eq 1\n```\n")
        proof_report = run("prove", "--no-stamp", "proven")
        assert "Leaves: 1 total" in proof_report and "Proofs: 1 total" in proof_report and "1 valid" in proof_report
        assert "\nProof:\n" in proof.read_text()
        run("prove", "proven")
        assert "\nProof:\n" in proof.read_text()
        assert proof.read_text().startswith("---\nstatus: green\n")
        proof.write_text("Failing.\n\nProof:\n\n```bash\nfalse\n```\n")
        run("prove", "--no-stamp", "proven", expected=1)
        assert "status: brown" not in proof.read_text()
    print("kt integration checks passed")


if __name__ == "__main__":
    main()
