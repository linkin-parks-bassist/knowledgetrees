#!/usr/bin/env python3
"""Every documented CLI --json mode emits exactly one parseable JSON document."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

KT = Path(__file__).resolve().parents[1] / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt cli json ") as directory:
        base = Path(directory)
        home = base / "home"
        project = home / "project"
        local = project / ".knowledge"
        global_root = home / ".knowledge"
        (local / "where/am").mkdir(parents=True)
        (local / "where/am/i.md").write_text("Project orientation.\n")
        (global_root / "how/to/use").mkdir(parents=True)
        (global_root / "how/to/use/knowledgetrees.md").write_text("Canonical procedure.\n")
        config = base / "config.json"
        config.write_text(json.dumps({"roots": {
            "global": {"path": str(global_root), "access": "allow"}}}))
        env = {**os.environ, "HOME": str(home), "KT_CONFIG": str(config),
               "KT_GLOBAL_ROOT": str(global_root), "NO_COLOR": "1",
               "KT_ACCESS_STATE_DIR": str(base / "access")}

        def run(*args, expected=0, content=None, cwd=None):
            result = subprocess.run([str(KT), *args], cwd=cwd or project, env=env,
                                    text=True, input=content, capture_output=True)
            assert result.returncode == expected, (args, result.stdout, result.stderr)
            assert "\033[" not in result.stdout and "\033[" not in result.stderr
            assert not result.stdout or result.stdout.endswith("\n"), (args, result.stdout)
            assert not result.stderr or result.stderr.endswith("\n"), (args, result.stderr)
            return result

        def as_json(*args, expected=0, content=None, cwd=None):
            result = run(*args, expected=expected, content=content, cwd=cwd)
            value = json.loads(result.stdout)
            assert isinstance(value, (dict, list)), (args, result.stdout)
            return value, result

        def digest(path):
            return hashlib.sha256(Path(path).read_bytes()).hexdigest()

        def leaf_path(address):
            root, relative = address.split(":", 1)
            return (local if root == "local" else global_root) / relative

        info, _ = as_json("info", "--no-prove", "--json")
        assert "Canonical procedure." in info["text"] and "Project orientation." in info["text"]

        oversized = "word " * 501
        empty = base / "empty"
        empty.mkdir()
        run("init", oversized, cwd=empty, expected=5)
        assert not (empty / ".knowledge").exists()
        run("add", "what is excess", "-", "--local", content=oversized, expected=5)
        run("add", "what is excess", "word " * 498, "--local", "--unresolved",
            "--blocker", "missing", "--next-check", "investigate", expected=5)
        assert not leaf_path("local:what/is/excess.md").exists()
        full, _ = as_json("add", "what is full", "word " * 500, "--local", "--json")
        small, _ = as_json("add", "what is tiny", "word", "--local", "--json")
        run("undo", full["address"], "--before", "-", content=oversized, expected=5)
        for flags in ([], ["--dry-run"]):
            run("combine", full["address"], small["address"], "-o", "local:overflow.md",
                *flags, expected=5)
            assert not leaf_path("local:overflow.md").exists()
        for entry in (full, small):
            assert digest(leaf_path(entry["address"])) == entry["revision"]
            run("rm", entry["address"], "--expect", entry["revision"])

        preview, _ = as_json("add", "what is json dry", "Dry body.", "--local",
                             "--dry-run", "--json")
        assert preview["address"] == "local:what/is/json/dry.md"
        assert preview["dry_run"] is True and preview["content"].endswith("Dry body.\n")
        assert not leaf_path(preview["address"]).exists()

        added, _ = as_json("add", "what is json dry", "Dry body.", "--local", "--json")
        leaf = leaf_path(added["address"])
        assert added["dry_run"] is False and added["path"] == str(leaf)
        assert added["revision"] == digest(leaf) and "Dry body." in leaf.read_text()

        opened, _ = as_json("open", "local:what/is/json/dry.md", "--json")
        assert opened["address"] == "local:what/is/json/dry.md"
        assert opened["source"] == "Dry body.\n" and opened["rendered"] == "Dry body.\n"
        assert opened["revision"] == digest(leaf) and opened["stored"] == leaf.read_text()

        dictionary, _ = as_json("dict", "--json")
        assert "dry" in dictionary and "json" in dictionary

        found, _ = as_json("find", "json dry", "--json")
        assert "summary" in found and any(
            item["address"] == opened["address"] for item in found["results"])

        grepped, _ = as_json("grep", "Dry body", "--json")
        assert grepped["found"] >= 1 and any(
            item["address"] == opened["address"] and item["text"] == "Dry body."
            for item in grepped["matches"])

        status, _ = as_json("status", "--local", "--json")
        assert status["counts"]["brown"] == 0 and status["counts"]["green"] >= 1

        audit, _ = as_json("audit", "--local", "--json")
        assert audit["scanned"] >= 1 and audit["leaves"] == []

        roots, _ = as_json("roots", "--json")
        assert [item["label"] for item in roots] == ["local", "global"]

        grants, _ = as_json("grants", "--json")
        assert {item["label"] for item in grants} >= {"local", "global"}

        proved, _ = as_json("prove", "--local", "--no-stamp", "--json")
        assert proved["leaves"]["total"] >= 1 and proved["status"] == "SUCCESS"

        revision = digest(leaf)
        rewrite_preview, _ = as_json(
            "rewrite", "local:what/is/json/dry.md", revision, "Changed body.\n",
            "--dry-run", "--json")
        assert rewrite_preview["dry_run"] is True and rewrite_preview["changed"] is True
        assert "+Changed body." in rewrite_preview["diff"]
        assert len(rewrite_preview["revision"]) == 64 and digest(leaf) == revision

        rewritten, _ = as_json(
            "rewrite", "local:what/is/json/dry.md", revision, "Changed body.\n",
            "--json")
        assert rewritten["changed"] is True and rewritten["dry_run"] is False
        assert rewritten["revision"] == digest(leaf) and "Changed body." in leaf.read_text()

        unchanged, _ = as_json(
            "rewrite", "local:what/is/json/dry.md", rewritten["revision"],
            "Changed body.\n", "--json")
        assert unchanged["changed"] is False and unchanged["diff"] is None
        assert unchanged["revision"] == rewritten["revision"]

        revision = digest(leaf)
        renew_preview, _ = as_json(
            "renew", "local:what/is/json/dry.md", revision, "--dry-run", "--json")
        assert renew_preview["dry_run"] is True
        assert renew_preview["address"] == "local:what/is/json/dry.md"
        assert "+checked_at:" in renew_preview["diff"] and digest(leaf) == revision

        renewed, _ = as_json("renew", "local:what/is/json/dry.md", revision, "--json")
        assert renewed["dry_run"] is False and renewed["status"] == "green"
        assert renewed["revision"] == digest(leaf)
        assert renewed["checked_at"] in leaf.read_text()

        missing = run("undo", "local:what/is/json/dry.md", expected=2)
        assert "--before FILE" in missing.stderr and "stdin" in missing.stderr
        assert "server session" not in missing.stderr and digest(leaf) == renewed["revision"]
        empty = run("undo", "local:what/is/json/dry.md", "--before", "-", content="", expected=2)
        assert "nonempty" in empty.stderr and digest(leaf) == renewed["revision"]
        undo_preview, _ = as_json(
            "undo", "local:what/is/json/dry.md", "--before", "-",
            "--dry-run", "--json", content="Dry body.\n")
        assert undo_preview["dry_run"] is True and undo_preview["changed"] is True
        assert "-Changed body." in undo_preview["diff"]
        revision = digest(leaf)
        undone, _ = as_json(
            "undo", "local:what/is/json/dry.md", "--revision", revision,
            "--before", "-", "--json", content="Dry body.\n")
        assert undone["dry_run"] is False and undone["revision"] == digest(leaf)
        assert "Dry body." in leaf.read_text() and "Changed body." not in leaf.read_text()

        disposable, _ = as_json(
            "add", "what is disposable json", "Disposable.", "--local", "--json")
        disposable_path = leaf_path(disposable["address"])
        revision = digest(disposable_path)
        remove_preview, _ = as_json(
            "rm", disposable["address"], "--expect", revision, "--dry-run", "--json")
        assert remove_preview["removed"] is False and remove_preview["dry_run"] is True
        removed, _ = as_json(
            "rm", disposable["address"], "--expect", revision, "--json")
        assert removed["removed"] is True and removed["dry_run"] is False
        assert not disposable_path.exists()

        movable, _ = as_json(
            "add", "what is movable json", "Movable.", "--local", "--json")
        source = movable["address"]
        destination = "local:what/is/movable/moved.md"
        revision = digest(leaf_path(source))
        move_preview, _ = as_json(
            "mv", source, destination, "--expect", revision, "--dry-run", "--json")
        assert move_preview["dry_run"] is True and move_preview["repaired"] == []
        assert move_preview["source"] == source and move_preview["destination"] == destination
        moved, _ = as_json(
            "mv", source, destination, "--expect", revision, "--json")
        assert moved["dry_run"] is False and moved["repaired"] == []
        assert isinstance(moved["linked"], bool)
        assert not leaf_path(source).exists() and leaf_path(destination).exists()

        revision = digest(leaf_path(destination))
        identity_preview, _ = as_json(
            "mv", destination, destination, "--expect", revision, "--dry-run", "--json")
        assert identity_preview["unchanged"] is True and identity_preview["dry_run"] is True
        same, _ = as_json(
            "mv", destination, destination, "--expect", revision, "--json")
        assert same["unchanged"] is True and same["source"] == destination
        assert same["destination"] == destination and same["dry_run"] is False

        target, _ = as_json(
            "add", "what is inline target", "Inline target.", "--local", "--json")
        referrer, _ = as_json(
            "add", "what is inline referrer", f"![[{target['address'].split(':', 1)[1]}]]\n",
            "--local", "--json")
        target_path = leaf_path(target["address"])
        revision = digest(target_path)
        rename = "local:what/is/inline/renamed.md"
        inline_preview, _ = as_json(
            "mv", target["address"], rename, "--expect", revision,
            "--dry-run", "--json")
        assert inline_preview["dry_run"] is True
        assert inline_preview["repaired"] == [referrer["address"]]
        inline_moved, _ = as_json(
            "mv", target["address"], rename, "--expect", revision, "--json")
        assert inline_moved["dry_run"] is False
        assert inline_moved["repaired"] == [referrer["address"]]
        assert isinstance(inline_moved["linked"], bool)
        assert not target_path.exists() and leaf_path(rename).exists()
        assert "inline/renamed.md" in leaf_path(referrer["address"]).read_text()

        first, _ = as_json(
            "add", "what is combined alpha", "Alpha combined.", "--local", "--json")
        second, _ = as_json(
            "add", "what is combined beta", "Beta combined.", "--local", "--json")
        combined_destination = "local:what/is/combined/result.md"
        combine_preview, _ = as_json(
            "combine", first["address"], second["address"], "-o", combined_destination,
            "--dry-run", "--json")
        assert combine_preview["destination"] == combined_destination
        assert combine_preview["dry_run"] is True and combine_preview["removed"] == 2
        assert combine_preview["content"].index("Alpha combined.") < combine_preview["content"].index("Beta combined.")
        assert hashlib.sha256(combine_preview["content"].encode()).hexdigest() == combine_preview["revision"]
        assert not leaf_path(combined_destination).exists()
        assert leaf_path(first["address"]).exists() and leaf_path(second["address"]).exists()

        combined, _ = as_json(
            "combine", first["address"], second["address"], "-o", combined_destination,
            "--json")
        destination_path = leaf_path(combined_destination)
        assert combined["dry_run"] is False and combined["removed"] == 2
        assert combined["revision"] == digest(destination_path)
        assert not leaf_path(first["address"]).exists() and not leaf_path(second["address"]).exists()
        assert "Alpha combined." in destination_path.read_text()

        third, _ = as_json(
            "add", "what is combined gamma", "Gamma combined.", "--local", "--json")
        revision = digest(destination_path)
        replace_preview, _ = as_json(
            "combine", third["address"], "-o", combined_destination,
            "--expect", revision, "--dry-run", "--json")
        assert replace_preview["dry_run"] is True and replace_preview["removed"] == 1
        assert "+Gamma combined." in replace_preview["diff"]
        assert len(replace_preview["revision"]) == 64 and digest(destination_path) == revision
        assert leaf_path(third["address"]).exists()

        replaced, _ = as_json(
            "combine", third["address"], "-o", combined_destination,
            "--expect", revision, "--json")
        assert replaced["dry_run"] is False and replaced["removed"] == 1
        assert replaced["revision"] == digest(destination_path)
        assert not leaf_path(third["address"]).exists()
        assert "Gamma combined." in destination_path.read_text()

        human_preview = run(
            "combine", "local:what/is/combined/result.md", "-o",
            "local:what/is/combined/human.md", "--dry-run").stdout
        assert human_preview.startswith("Would coalesce 1 leaves -> ") and "Gamma combined." in human_preview

        fresh = base / "fresh"
        fresh.mkdir()
        initialized, init_result = as_json(
            "init", "--project", "--json", "Fresh orientation.\n", cwd=fresh)
        assert init_result.stderr == ""
        assert initialized["name"]
        assert initialized["label"] == "local"
        assert initialized["path"] == str((fresh / ".knowledge").resolve())
        assert initialized["policy"] == "ask" and initialized["project"] is True
        assert initialized["branches"] == [
            "how", "what", "where", "why", "does", "is"]
        assert initialized["orientation"] == str(
            (fresh / ".knowledge/where/am/i.md").resolve())
        assert (fresh / ".knowledge/where/am/i.md").read_text() == "Fresh orientation.\n"
        assert (fresh / ".knowledge/what/is/the/spec.md").read_bytes() == b""
        assert (fresh / ".knowledge/what/is/the/plan.md").read_bytes() == b""
        assert json.loads(config.read_text())["roots"][initialized["name"]] == {
            "path": initialized["path"], "access": "ask"}

        registered_tree = base / "registered-tree"
        registered_tree.mkdir()
        registered, _ = as_json(
            "register", "json-extra", str(registered_tree), "--json")
        assert registered["name"] == "json-extra"
        assert registered["path"] == str(registered_tree.resolve())
        assert registered["policy"] == "ask" and registered["created"] is True
        roots_before = json.loads(config.read_text())["roots"]
        assert roots_before["json-extra"] == {
            "path": str(registered_tree.resolve()), "access": "ask"}
        repeated, _ = as_json(
            "register", "different-name", str(registered_tree), "--json")
        # Re-registering a known path adopts the requested name so the
        # `NAME:` qualifier works, carrying the stored policy with it.
        assert repeated["name"] == "different-name"
        assert repeated["path"] == str(registered_tree.resolve())
        assert repeated["policy"] == "ask" and repeated["created"] is False
        roots_after = json.loads(config.read_text())["roots"]
        assert "json-extra" not in roots_after
        assert roots_after["different-name"] == roots_before["json-extra"]
        # The adopted name must not belong to another path, and reserved or
        # malformed names stay refused.
        clash = base / "clash-tree"
        clash.mkdir()
        # The adopted name belongs to its path and refuses another one;
        # the renamed-away key is free for a fresh registration.
        output = run("register", "different-name", str(clash), expected=2)
        assert "different path" in output.stderr
        output = run("register", "local", str(clash), expected=2)
        assert "lowercase" in output.stderr
        freed, _ = as_json("register", "json-extra", str(clash), "--json")
        assert freed["name"] == "json-extra" and freed["created"] is True
        assert "--json" in run("init", "--help").stdout
        assert "--json" in run("register", "--help").stdout

    print("CLI JSON checks passed")


if __name__ == "__main__":
    main()
