#!/usr/bin/env python3
"""Integration checks for the knowledge-tree installer."""

from pathlib import Path
import json
import os
import runpy
import shutil
import subprocess
import sys
import tempfile
import tomllib


REPOSITORY = Path(__file__).resolve().parents[1]
INSTALLER = REPOSITORY / "install"
SYNC = REPOSITORY / "sync-kt-instructions.py"


def run(*arguments: str, expected: int = 0, answer: str = "Y\n") -> subprocess.CompletedProcess[str]:
    completed = subprocess.run(
        [str(INSTALLER), *arguments],
        cwd=REPOSITORY,
        text=True,
        input=answer,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    assert completed.returncode == expected, (completed.stdout, completed.stderr)
    return completed


def main() -> None:
    merge = runpy.run_path(str(INSTALLER))["opencode_config_text"]
    functions = runpy.run_path(str(INSTALLER))
    server = Path("/example-user/.knowledge/.tools/kt-mcp")
    legacy_codex = '[mcp_servers.knowledgetrees]\ncommand = "python3"\nargs = ' + json.dumps([str(server)]) + '\n'
    migrated = functions["codex_mcp_text"](legacy_codex, server)
    assert tomllib.loads(migrated)["mcp_servers"]["knowledgetrees"] == {"command": str(server), "args": []}
    assert functions["codex_mcp_text"](migrated, server) == migrated
    for v2 in (False, True):
        legacy_entry = {"type": "local", "command": ["python3", str(server)], "custom": "keep"}
        mcp = {"servers": {"knowledgetrees": legacy_entry}} if v2 else {"knowledgetrees": legacy_entry}
        migrated = functions["opencode_mcp_text"](json.dumps({"mcp": mcp}), server)
        entries = json.loads(migrated)["mcp"]
        entry = entries["servers"]["knowledgetrees"] if v2 else entries["knowledgetrees"]
        assert entry == {"type": "local", "command": [str(server)], "custom": "keep"}
        assert functions["opencode_mcp_text"](migrated, server) == migrated
    with tempfile.TemporaryDirectory(prefix="kt-legacy-mcp-") as temporary:
        config = Path(temporary) / "mcp-config.json"
        config.write_text(json.dumps({"mcpServers": {"knowledgetrees": {"command": "python3", "args": [str(server)], "tools": ["*"]}}}))
        migrated = functions["copilot_mcp_bytes"](config, server)
        assert json.loads(migrated)["mcpServers"]["knowledgetrees"] == {"command": str(server), "args": [], "tools": ["*"]}
        config.write_bytes(migrated)
        assert functions["copilot_mcp_bytes"](config, server) == migrated
    hypothetical_home = Path("/example-user")
    scoped = "/example-user/.knowledge/**"
    reordered = merge(json.dumps({"permission": {"read": {scoped: "allow", "*": "deny"}}}), hypothetical_home)
    assert list(json.loads(reordered)["permission"]["read"]).index(scoped) > 0
    assert merge(reordered, hypothetical_home) == reordered

    with tempfile.TemporaryDirectory(prefix="knowledgetrees-install-test-") as temporary:
        target_home = Path(temporary) / "user"
        home_arguments = ("--home", str(target_home))

        dry_home = Path(temporary) / "dry-run-user"
        dry_run = run("--home", str(dry_home), "--dry-run")
        assert "Would hard-link" in dry_run.stdout
        assert not dry_home.exists()
        assert "[n/Y]" in dry_run.stdout

        for reply in ("n\n", ""):
            denied_home = Path(temporary) / ("denied-user" if reply else "eof-user")
            denied = run("--home", str(denied_home), expected=2, answer=reply)
            assert "cancelled" in denied.stdout
            assert not denied_home.exists(), "consent must precede every write"

        accepted_home = Path(temporary) / "default-consent-user"
        run("--home", str(accepted_home), answer="\n")
        assert (accepted_home / ".knowledge").is_dir()

        malformed_home = Path(temporary) / "malformed-config-user"
        malformed_config = malformed_home / ".config/opencode/opencode.json"
        malformed_config.parent.mkdir(parents=True)
        malformed_config.write_text("{broken")
        run("--home", str(malformed_home), expected=2)
        assert malformed_config.read_text() == "{broken"
        assert not (malformed_home / ".knowledge").exists()

        broken_claude_home = Path(temporary) / "broken-claude-user"
        broken_claude = broken_claude_home / ".claude/settings.json"
        broken_claude.parent.mkdir(parents=True)
        broken_claude.write_text('{"hooks": {"Stop": "not an array"}}')
        run("--home", str(broken_claude_home), expected=2)
        assert not (broken_claude_home / ".knowledge").exists()
        assert "not an array" in broken_claude.read_text()

        broken_hooks_home = Path(temporary) / "broken-hooks-user"
        broken_hooks = broken_hooks_home / ".codex/hooks.json"
        broken_hooks.parent.mkdir(parents=True)
        broken_hooks.write_text('{"hooks": {"Stop": "not an array"}}')
        run("--home", str(broken_hooks_home), expected=2)
        assert not (broken_hooks_home / ".knowledge").exists()
        assert "not an array" in broken_hooks.read_text()

        codex_skill = target_home / ".codex" / "skills" / "knowledgetrees" / "SKILL.md"
        retired_shared_skill = target_home / ".agents" / "skills" / "knowledgetrees-capture" / "SKILL.md"
        retired_shared_skill.parent.mkdir(parents=True)
        retired_shared_skill.write_text("Retired archival skill.\n")
        retired_leaf = target_home / ".knowledge/what/is/the/capture/signal/for/new/knowledge.md"
        retired_leaf.parent.mkdir(parents=True)
        retired_leaf.write_text("Retired archival answer.\n")
        codex_config = target_home / ".codex" / "config.toml"
        codex_config.parent.mkdir(parents=True)
        codex_config.write_text(
            'model = "example-model"\n\n'
            "[[skills.config]]\n"
            f'path = "{codex_skill}"\n'
            "enabled = false\n"
            "# BEGIN KNOWLEDGETREES SKILL\n"
            "[[skills.config]]\n"
            f'path = "{target_home / ".codex/skills/knowledgetrees-reconcile/SKILL.md"}"\n'
            "enabled = true\n"
            "# END KNOWLEDGETREES SKILL\n"
            "[desktop]\n"
            "followUpQueueMode = \"steer\"\n"
        )
        codex_hooks = target_home / ".codex/hooks.json"
        unrelated_hook = {"hooks": [{"type": "command", "command": "existing-review-command"}]}
        codex_hooks.write_text(json.dumps({"description": "existing hooks", "hooks": {"Stop": [unrelated_hook], "PreToolUse": [{"matcher": "Bash", "hooks": [{"type": "command", "command": f"python3 {target_home}/.knowledge/.tools/kt-hooks codex before"}, {"type": "command", "command": "unrelated-pre-check"}]}]}}))
        claude_settings = target_home / ".claude/settings.json"
        claude_settings.parent.mkdir(parents=True)
        claude_settings.write_text(json.dumps({"theme": "dark", "hooks": {"Stop": [unrelated_hook]}}))
        claude_settings.chmod(0o640)
        instructions = target_home / "user-instructions.md"
        instructions.write_text("# Existing user instructions\n\n<!-- BEGIN KNOWLEDGETREES BOOTSTRAP -->\nLegacy bootstrap.\n<!-- END KNOWLEDGETREES BOOTSTRAP -->\n")
        agents_path = target_home / "AGENTS.md"
        agents_path.symlink_to(instructions.name)

        opencode_config = target_home / ".config" / "opencode" / "opencode.json"
        opencode_config.parent.mkdir(parents=True)
        opencode_config.write_text(json.dumps({"model": "example/local-model", "permission": {
            "skill": {"*": "deny", "knowledgetrees-capture": "allow"},
            "read": {"*": "ask"}, "edit": {"*": "deny"}
        }}))

        retirement_guard = run(*home_arguments, expected=2)
        assert str(retired_leaf) in retirement_guard.stderr
        installation = run(*home_arguments, "--force")
        assert "WARNING" in installation.stdout and "WRITE" in installation.stdout
        knowledge = target_home / ".knowledge"
        hooks = json.loads(codex_hooks.read_text())
        assert hooks["description"] == "existing hooks" and hooks["hooks"]["Stop"][0] == unrelated_hook
        assert len(hooks["hooks"]["Stop"]) == 2
        assert hooks["hooks"]["Stop"][1]["hooks"][0]["command"].endswith("codex stop")
        assert hooks["hooks"]["PreToolUse"][0]["matcher"] == "Bash"
        assert hooks["hooks"]["PreToolUse"][0]["hooks"] == [{"type": "command", "command": "unrelated-pre-check"}]
        assert hooks["hooks"]["SessionStart"][0]["matcher"] == "^(startup|resume|clear|compact)$"
        assert hooks["hooks"]["SessionStart"][0]["hooks"][0]["command"].endswith("codex start")
        claude_config = json.loads(claude_settings.read_text())
        assert claude_config["theme"] == "dark" and claude_config["hooks"]["Stop"][0] == unrelated_hook
        assert len(claude_config["hooks"]["Stop"]) == 2
        assert claude_config["hooks"]["Stop"][1]["hooks"][0]["command"].endswith("claude stop")
        assert "matcher" not in claude_config["hooks"]["Stop"][1]
        assert set(claude_config["hooks"]) == {"SessionStart", "Stop"}
        assert claude_config["hooks"]["SessionStart"][0]["matcher"] == "startup|resume|clear|compact"
        assert claude_config["hooks"]["SessionStart"][0]["hooks"][0]["command"].endswith("claude start")
        assert claude_settings.stat().st_mode & 0o777 == 0o640
        assert (knowledge / ".tools/kt-hooks").is_file()
        assert os.access(knowledge / ".tools/kt-hooks", os.X_OK)
        assert (target_home / ".config/opencode/plugins/knowledgetrees.js").read_bytes() == (REPOSITORY / "tools/kt-opencode.mjs").read_bytes()
        copilot_hooks = json.loads((target_home / ".copilot/hooks/knowledgetrees.json").read_text())
        assert set(copilot_hooks["hooks"]) == {"sessionStart", "agentStop"}
        assert copilot_hooks["hooks"]["agentStop"][0]["args"][-2:] == ["copilot", "stop"]
        assert copilot_hooks["hooks"]["sessionStart"][0]["args"][-2:] == ["copilot", "start"]
        server = knowledge / ".tools/kt-mcp"
        assert server.read_bytes() == (REPOSITORY / "tools/kt-mcp").read_bytes() and os.access(server, os.X_OK)
        assert tomllib.loads(codex_config.read_text())["mcp_servers"]["knowledgetrees"] == {"command": str(server), "args": []}
        assert json.loads(opencode_config.read_text())["mcp"]["knowledgetrees"] == {"type": "local", "command": [str(server)], "enabled": True}
        assert json.loads((target_home / ".copilot/mcp-config.json").read_text())["mcpServers"]["knowledgetrees"]["args"] == []
        if shutil.which("claude"):
            assert "knowledgetrees" in json.loads((target_home / ".claude.json").read_text())["mcpServers"]
        canonical = knowledge / "how" / "to" / "use" / "knowledgetrees.md"
        shared_skill = target_home / ".agents" / "skills" / "knowledgetrees" / "SKILL.md"
        orientation = knowledge / "where" / "am" / "i.md"

        assert "How to navigate this tree" in orientation.read_text()
        for branch in ("how/", "what/", "where/", "why/", "does/", "is/"):
            assert branch in orientation.read_text()
        assert canonical.is_file()
        assert "revised_at:" in canonical.read_text()
        for leaf in knowledge.rglob("*.md"):
            assert "scope: public knowledge-tree example" not in leaf.read_text()
        assert not (knowledge / "what" / "is" / "the" / "spec.md").exists()
        assert os.access(knowledge / ".tools/kt", os.X_OK)
        assert (target_home / ".local/bin/kt").is_symlink()
        assert (target_home / ".local/bin/kt").samefile(knowledge / ".tools/kt")
        assert not canonical.is_symlink()
        assert not shared_skill.is_symlink()
        assert not codex_skill.exists()
        assert canonical.stat().st_dev == shared_skill.stat().st_dev
        assert canonical.stat().st_ino == shared_skill.stat().st_ino
        assert "kt info" in canonical.read_text()
        assert "first move of every task" not in canonical.read_text()
        assert "For every new question, use kt first" in canonical.read_text()
        assert "A miss is not proof of absence" in canonical.read_text()
        assert "before the next unrelated tool call or completion" in canonical.read_text()
        for name in ("how/to/add/knowledge/leaves.md", "how/to/maintain/a/knowledge/tree.md",
                     "how/should/an/agent/traverse/a/knowledge/tree.md"):
            assert (knowledge / name).is_file()
        assert {p.name for p in (knowledge / ".tools").iterdir()} == {"kt", "kt-hooks", "kt-mcp"}

        assert agents_path.is_symlink()
        agents = agents_path.read_text()
        assert agents == "# Existing user instructions\n"
        config = codex_config.read_text()
        assert 'model = "example-model"' in config
        assert "/.codex/skills/knowledgetrees" not in config
        assert "BEGIN KNOWLEDGETREES SKILL" not in config
        parsed_config = tomllib.loads(config)
        assert parsed_config["desktop"]["followUpQueueMode"] == "steer"
        installed_skills = runpy.run_path(str(INSTALLER))["SKILL_LEAVES"]
        for name, relative in installed_skills.items():
            owner = knowledge / relative
            assert (f"name: {name}" in owner.read_text() or
                    f'name: "{name}"' in owner.read_text())
            assert "status:" in owner.read_text()
            assert "  ---" not in owner.read_text(), "frontmatter delimiter must not be nested"
            assert owner.read_text().count("\n---\n") == 1
            assert "kt" in owner.read_text()
            assert "unrelated tool call" in owner.read_text()
            for harness in (".agents", ".claude"):
                entry = target_home / harness / "skills" / name / "SKILL.md"
                assert not entry.is_symlink()
                assert entry.samefile(owner)
        opencode = json.loads(opencode_config.read_text())
        assert opencode["model"] == "example/local-model"
        permissions = opencode["permission"]
        assert permissions["read"]["*"] == "ask"
        assert permissions["edit"]["*"] == "deny"
        assert permissions["skill"]["*"] == "deny"
        assert permissions["skill"]["knowledgetrees"] == "allow"
        assert "knowledgetrees-capture" not in permissions["skill"]
        for name in installed_skills:
            assert permissions["skill"][name] == "allow"
        for name in (".knowledge", ".agents"):
            pattern = str(target_home / name) + "/**"
            assert permissions["read"][pattern] == "allow"
            assert permissions["external_directory"][pattern] == "allow"
        assert permissions["edit"][str(knowledge) + "/**"] == "allow"
        assert permissions["edit"][str(target_home / ".agents") + "/**"] == "ask"

        orientation.write_text("Local environment orientation.\n")
        rerun = run(*home_arguments, answer="")
        assert len(json.loads(codex_hooks.read_text())["hooks"]["Stop"]) == 2, "reinstalling does not duplicate"
        assert len(json.loads(claude_settings.read_text())["hooks"]["Stop"]) == 2, "reinstalling does not duplicate"
        assert codex_config.read_text().count("[mcp_servers.knowledgetrees]") == 1
        assert list(json.loads(opencode_config.read_text())["mcp"]) == ["knowledgetrees"]
        assert "[n/Y]" not in rerun.stdout
        assert orientation.read_text().startswith("---\nstatus: green\n")
        assert orientation.read_text().endswith("Local environment orientation.\n")
        assert agents_path.read_text() == "# Existing user instructions\n"
        assert not retired_shared_skill.exists()
        assert not retired_leaf.exists()
        assert "/.codex/skills/knowledgetrees" not in codex_config.read_text()
        for name, relative in installed_skills.items():
            assert (target_home / ".agents/skills" / name / "SKILL.md").samefile(knowledge / relative)

        reconcile_owner = knowledge / installed_skills["knowledgetrees-reconcile"]
        proof_owner = knowledge / "how/to/use/knowledgetree/hooks.md"
        proof_content = proof_owner.read_text()
        assert "\nProof:\n" in proof_content
        proof_owner.write_text(proof_content.replace("\nProof:\n", "\nProof: stale-validation-metadata\n", 1))
        run(*home_arguments, expected=2)
        assert "Proof: stale-validation-metadata" in proof_owner.read_text()
        proof_owner.write_text(proof_content.replace("status: green", "status: brown", 1))
        run(*home_arguments, expected=2)
        assert "status: brown" in proof_owner.read_text()
        proof_owner.write_text(proof_content)
        reconcile_owner.write_text(reconcile_owner.read_text() + "\nLocal customization.\n")
        customized = reconcile_owner.read_bytes()
        inode = reconcile_owner.stat().st_ino
        opencode_before = opencode_config.read_bytes()
        registry = knowledge / ".tools/roots.json"
        registry.write_text('{"roots":{"private":{"path":"/example/private","access":"ask"}},"projects":{}}')
        registered = registry.read_bytes()
        run(*home_arguments, "--hooks-only", answer="")
        assert registry.read_bytes() == registered
        assert reconcile_owner.read_bytes() == customized and reconcile_owner.stat().st_ino == inode
        assert opencode_config.read_bytes() == opencode_before
        assert (target_home / ".agents/skills/knowledgetrees-reconcile/SKILL.md").samefile(reconcile_owner)
        run(*home_arguments, expected=2)
        assert "Local customization" in reconcile_owner.read_text()
        run(*home_arguments, "--force")
        assert "Local customization" not in reconcile_owner.read_text()
        for name, relative in installed_skills.items():
            for harness in (".agents", ".claude"):
                assert (target_home / harness / "skills" / name / "SKILL.md").samefile(knowledge / relative)

        subprocess.run([sys.executable, str(SYNC), "--home", str(target_home)], check=True)
        for name, relative in installed_skills.items():
            for harness in (".agents", ".claude"):
                assert (target_home / harness / "skills" / name / "SKILL.md").samefile(knowledge / relative)
            assert not (target_home / ".codex/skills" / name / "SKILL.md").exists()

        changed_leaf = knowledge / "what" / "is" / "a" / "knowledge" / "tree.md"
        changed_leaf.write_text("Customized content.\n")
        conflict = run(*home_arguments, expected=2)
        assert "Refusing to overwrite" in conflict.stderr
        run(*home_arguments, "--force")
        assert "Customized content" not in changed_leaf.read_text()
        assert canonical.stat().st_ino == shared_skill.stat().st_ino

        proof_environment = os.environ.copy()
        proof_environment["HOME"] = str(target_home)
        subprocess.run(
            [str(knowledge / ".tools/kt"), "prove", "--root", str(knowledge)],
            cwd=target_home,
            env=proof_environment,
            check=True,
        )
        agents_path.unlink()
        agents_path.write_text("<!-- BEGIN KNOWLEDGETREES BOOTSTRAP -->\nLegacy bootstrap.\n<!-- END KNOWLEDGETREES BOOTSTRAP -->\n")
        run(*home_arguments)
        assert not agents_path.exists()
        run(*home_arguments)
        assert not agents_path.exists()

    with tempfile.TemporaryDirectory(prefix="knowledgetrees-mcp-test-") as temporary:
        custom = Path(temporary) / "custom"
        (custom / ".copilot").mkdir(parents=True)
        (custom / ".copilot/mcp-config.json").write_text(json.dumps({"mcpServers": {
            "knowledgetrees": {"type": "local", "command": "custom"}, "other": {"command": "keep"}}}))
        (custom / ".codex").mkdir()
        (custom / ".codex/config.toml").write_text('[mcp_servers.knowledgetrees]\ncommand = "custom"\n')
        run("--home", str(custom), "--no-mcp")
        assert not (custom / ".knowledge/.tools/kt-mcp").exists()
        assert "kt-mcp" not in (custom / ".codex/config.toml").read_text()
        run("--home", str(custom))
        registered = json.loads((custom / ".copilot/mcp-config.json").read_text())["mcpServers"]
        assert registered["knowledgetrees"]["command"] == "custom" and registered["other"] == {"command": "keep"}
        assert tomllib.loads((custom / ".codex/config.toml").read_text())["mcp_servers"]["knowledgetrees"]["command"] == "custom"
        broken = Path(temporary) / "broken"
        (broken / ".copilot").mkdir(parents=True)
        (broken / ".copilot/mcp-config.json").write_text('{"mcpServers": []}')
        run("--home", str(broken), expected=2)
        assert not (broken / ".knowledge").exists()

    with tempfile.TemporaryDirectory(prefix="knowledgetrees-install-v2-") as temporary:
        home = Path(temporary) / "user"
        config = home / ".config/opencode2/opencode/opencode.json"
        config.parent.mkdir(parents=True)
        config.write_text(json.dumps({
            "model": "example/v2-model",
            "mcp": {"servers": {"unrelated": {"type": "local", "command": ["true"], "disabled": True}}},
            "permissions": [{"action": "*", "resource": "*", "effect": "allow"}],
            "plugins": [], "skills": [],
        }, indent=2) + "\n")
        run("--home", str(home))
        v2 = json.loads(config.read_text())
        assert v2["model"] == "example/v2-model", "V2 config must be merged, not replaced"
        assert v2["mcp"]["servers"]["unrelated"]["disabled"] is True
        server = home / ".knowledge/.tools/kt-mcp"
        assert v2["mcp"]["servers"]["knowledgetrees"] == {
            "type": "local", "command": [str(server)], "disabled": False}
        plugin_dir = home / ".config/opencode2/opencode/plugins/knowledgetrees"
        assert str(plugin_dir) in v2["plugins"]
        assert (plugin_dir / "index.mjs").read_bytes() == (REPOSITORY / "tools/kt-opencode2.mjs").read_bytes()
        assert str(home / ".agents/skills") in v2["skills"]
        rules = {(rule["action"], rule["resource"], rule["effect"]) for rule in v2["permissions"]}
        for name in (".knowledge", ".agents"):
            pattern = str(home / name) + "/**"
            assert ("read", pattern, "allow") in rules
            assert ("external_directory", pattern, "allow") in rules
        assert ("edit", str(home / ".knowledge") + "/**", "allow") in rules
        assert ("edit", str(home / ".agents") + "/**", "ask") in rules
        assert ("skill", "knowledgetrees", "allow") in rules
        assert not (home / ".config/opencode/opencode.json").exists(), "V1 config must not be invented"
        rerun = run("--home", str(home), answer="")
        assert "[n/Y]" not in rerun.stdout, "reinstall must be idempotent"
        assert json.loads(config.read_text()) == v2

    print("installer integration checks passed")


if __name__ == "__main__":
    try:
        main()
    except AssertionError as error:
        print(f"installer integration check failed: {error}", file=sys.stderr)
        raise
