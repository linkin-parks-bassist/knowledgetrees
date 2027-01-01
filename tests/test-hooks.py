#!/usr/bin/env python3
"""Hook protocol, isolation, deduplication, and continuation tests; no models."""
import json
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile

REPOSITORY = Path(__file__).resolve().parents[1]
HANDLER = REPOSITORY / "tools/kt-hooks"
KT = REPOSITORY / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt info hook test ") as temporary:
        root = Path(temporary)
        global_root = root / "global"
        (global_root / "how/to/use").mkdir(parents=True)
        (global_root / "how/to/use/knowledgetrees.md").write_text("Canonical procedure fixture.\n")
        (root / "config.json").write_text(json.dumps({"roots": {"fixture": {"path": str(root / "project/.knowledge"), "access": "allow"}, "global": {"path": str(global_root), "access": "allow"}}}))
        project = root / "project"
        (project / ".knowledge/where/am").mkdir(parents=True)
        (project / ".knowledge/where/am/i.md").write_text("Project orientation fixture.\n")
        proof_marker = root / "startup-proof-ran"
        proof_leaf = project / ".knowledge/what/is/startup-proof.md"
        proof_leaf.parent.mkdir(parents=True)
        proof_leaf.write_text(
            '---\nstatus: green\nrevised_at: "2026-09-30T00:00:00+00:00"\n---\n\n'
            f'Proof:\n\n```sh\ntouch "{proof_marker}"\n```\n'
        )
        base_env = {**os.environ, "KT_INFO_CLI": str(KT),
                    "KT_GLOBAL_ROOT": str(global_root),
                    "KT_CONFIG": str(root / "config.json")}

        def handle(harness, event, payload, overrides=None):
            environment = {**base_env, **(overrides or {})}
            result = subprocess.run([str(HANDLER), harness, event],
                                    input=json.dumps(payload), text=True,
                                    capture_output=True, env=environment)
            return json.loads(result.stdout), result.returncode

        # The maintenance reminder carries the current skill guidance.
        with tempfile.TemporaryDirectory(prefix="kt maintain text ") as state:
            maintain, code = handle("codex", "stop",
                                    {"session_id": "maintain-text", "stop_hook_active": False},
                                    {"KT_HOOK_STATE_DIR": state})
            assert code == 0
            text = maintain["reason"]
            for needle in ("knowledgetrees-maintenance skill", "frontier of relevant knowledge",
                           "old body is material to reconsider", "knowledgetrees.audit",
                           "schedules", "what/is/the/plan.md"):
                assert needle in text, needle

        for harness in ("codex", "opencode", "copilot", "claude"):
            sources = ("startup", "resume", "new") if harness == "copilot" else ("startup", "resume", "clear", "compact")
            for source in sources:
                result, code = handle(harness, "start", {"source": source, "cwd": str(project)})
                assert code == 0
                context = (result["hookSpecificOutput"]["additionalContext"]
                           if harness in ("codex", "claude") else result["additionalContext"])
                assert "Canonical procedure fixture." in context
                assert "Project orientation fixture." in context
                assert "proof check required" not in context
                assert "knowledgetrees.prove" not in context
                assert "Proofs: " not in context
                assert not proof_marker.exists(), "startup hooks must never execute project proofs"
        restricted = root / "restricted.json"
        restricted.write_text(json.dumps({
            "roots": {"global": {"path": str(global_root), "access": "allow"}},
            "actors": {"worker": {"roots": {str(project / ".knowledge"): "deny"}}},
            "projects": {str(project): {str(project / ".knowledge"): "allow"}}}))
        result, code = handle("opencode", "start", {"source": "startup", "cwd": str(project)},
                              {"KT_CONFIG": str(restricted), "KT_ACTOR": "worker"})
        assert code == 0 and "Canonical procedure fixture." in result["additionalContext"]
        assert "Project orientation fixture." not in result["additionalContext"]
        # Claude Code drops hook context past ~10,000 characters, so oversized `kt info` output is
        # replaced by an instruction to run it directly; other harnesses keep the full text.
        big, _ = handle("claude", "start", {"source": "startup", "cwd": str(project)},
                        {"KT_HOOK_CONTEXT_LIMIT": "200"})
        text = big["hookSpecificOutput"]["additionalContext"]
        assert "Call the knowledgetrees.info tool" in text and "Canonical procedure fixture." not in text
        assert len(text) < 700
        whole, _ = handle("codex", "start", {"source": "startup", "cwd": str(project)},
                          {"KT_HOOK_CONTEXT_LIMIT": "200"})
        assert "Canonical procedure fixture." in whole["hookSpecificOutput"]["additionalContext"]
        small, _ = handle("claude", "start", {"source": "startup", "cwd": str(project)})
        assert "Canonical procedure fixture." in small["hookSpecificOutput"]["additionalContext"]
        # Without an accessible ancestor orientation, `kt info` falls back to the global root.
        fallback, _ = handle("claude", "start", {"source": "startup", "cwd": str(root)})
        context = fallback["hookSpecificOutput"]["additionalContext"]
        assert "kt info failed" not in context and "Canonical procedure fixture." in context
        assert "no accessible ancestor .knowledge orientation" in context
        assert "proof check required" not in context
        assert "knowledgetrees.prove" not in context
        assert "Proofs: " not in context
        # A genuinely unusable `kt info` run (no global procedure) is still reported, not hidden.
        (global_root / "how/to/use/knowledgetrees.md").unlink()
        failed_info, _ = handle("codex", "start", {"source": "startup", "cwd": str(project)})
        assert "kt info failed" in failed_info["hookSpecificOutput"]["additionalContext"]
    for harness in ("codex", "copilot", "claude"):
        assert handle(harness, "start", {"source": "unexpected"}) == ({}, 0)
    for mode in ("default", "bypassPermissions", "plan", None):
        assert handle("codex", "before", {"permission_mode": mode}) == ({}, 0)
    # Failure detection is exercised through the public `after` hook: a reminder means the
    # tool response was classified as a failure.
    with tempfile.TemporaryDirectory(prefix="kt failure detect ") as state:
        counter = iter(range(10000))

        def failure(value, expected):
            payload = {"session_id": "failure-detect", "tool_use_id": f"call-{next(counter)}",
                       "tool_response": value}
            detected, code = handle("codex", "after", payload, {"KT_HOOK_STATE_DIR": state})
            assert code == 0
            assert bool(detected) == expected, value

        failure({"exit_code": 1}, True)
        failure({"exit_code": 0, "output": "Exit code: 1"}, False)
        failure({"isError": True}, True)
        failure({"resultType": "denied"}, True)
        failure({"content": [{"type": "text", "text": "Process exited with code 7\n"}]}, True)
        failure({"metadata": {"exit": 2}}, True)
        failure({"timed_out": True}, True)
        failure("Command exited with code 3.", True)
        failure({"metadata": {"exit": 0}, "output": "Exit code: 2"}, False)
        for text in ("error: failed operation", "fatal: not a git repository", "x.c:12:3: error: bad type",
                     "Traceback (most recent call last):", "ValueError: bad input", "bash: xyz: command not found",
                     "npm ERR! failed", "make: *** [all] Error 2", "SYNTH_BUILD_FAIL: CDC gate",
                     "\x1b[31mERROR: [Vivado] failed\x1b[0m"):
            failure(text, True)
        for text in ("", "0 errors, 0 warnings", "All tests passed", "This document discusses error messages.",
                     "warning: unused variable", "ERROR_RATE=0", "The command failed yesterday."):
            failure(text, False)
        failure({"exit_code": 0, "output": "ERROR: expected negative-test output"}, False)
        failure("ERROR: expected output\nExit code: 0", False)
    with tempfile.TemporaryDirectory(prefix="kt hooks test ") as temporary:
        state = Path(temporary) / "state"
        env = {**os.environ, "KT_HOOK_STATE_DIR": str(state)}

        def run(harness, event, payload, expected=0):
            result = subprocess.run([str(HANDLER), harness, event],
                                    input=json.dumps(payload), text=True, capture_output=True, env=env)
            assert result.returncode == expected, (result.stdout, result.stderr)
            return json.loads(result.stdout)

        # Dormant failure reminders still deduplicate receipts per session.
        for harness in ("codex", "copilot", "opencode"):
            def event(kind, **kwargs):
                return run(harness, kind, {"session_id": "session-one", **kwargs},
                           expected=2 if harness == "copilot" and kind == "failed" else 0)
            assert event("prompt", prompt="ordinary task") == {}
            response = event("after", tool_use_id="failed-shell", tool_response={"exit_code": 4})
            message = response.get("additionalContext", response.get("hookSpecificOutput", {}).get("additionalContext"))
            assert "check kt" in message and "knowledgetrees.add" in message
            assert event("after", tool_use_id="failed-shell", tool_response={"exit_code": 4}) == {}
            errors = run(harness, "failed", {"sessionID": "error-session", "callID": "error-one"},
                         expected=2 if harness == "copilot" else 0)
            assert errors
        broken = run("claude", "failed", {"session_id": "claude-one", "tool_use_id": "bad-1", "error": "Exit code 1", "is_interrupt": False})
        assert broken["hookSpecificOutput"]["hookEventName"] == "PostToolUseFailure"
        assert run("claude", "failed", {"session_id": "claude-one", "tool_use_id": "stopped", "is_interrupt": True}) == {}
        def reminded(result):
            return result.get("decision") == "block" or "additionalContext" in result.get("hookSpecificOutput", {})

        # Reminders are rate-limited per session; the default interval is five minutes.
        first = run("claude", "stop", {"session_id": "claude-rate", "stop_hook_active": False})
        assert "decision" not in first, "Claude Code gets context, not a blocking error"
        assert first["hookSpecificOutput"]["hookEventName"] == "Stop"
        assert "knowledgetrees-maintenance" in first["hookSpecificOutput"]["additionalContext"]
        codex_first = run("codex", "stop", {"session_id": "codex-rate", "stop_hook_active": False})
        assert codex_first["decision"] == "block" and "knowledgetrees-maintenance" in codex_first["reason"]
        assert run("claude", "stop", {"session_id": "claude-rate", "stop_hook_active": True}) == {}
        assert run("claude", "stop", {"session_id": "claude-rate", "stop_hook_active": False}) == {}, "within the interval"
        assert reminded(run("claude", "stop", {"session_id": "claude-other", "stop_hook_active": False}))
        env["KT_HOOK_MAINTENANCE_INTERVAL"] = "0"
        for harness in ("claude", "codex"):
            for _ in range(2):
                assert reminded(run(harness, "stop", {"session_id": f"{harness}-turns", "stop_hook_active": False}))
                assert run(harness, "stop", {"session_id": f"{harness}-turns", "stop_hook_active": True}) == {}
        # Without a continuation flag, stops alternate per session: turn, maintenance, turn.
        for harness in ("copilot", "opencode"):
            for session in ("alpha", "beta"):
                assert reminded(run(harness, "stop", {"sessionId": session}))
            assert run(harness, "stop", {"sessionId": "alpha"}) == {}, "maintenance must not trigger itself"
            assert reminded(run(harness, "stop", {"sessionId": "alpha"}))
            assert run(harness, "stop", {"sessionId": "beta"}) == {}
        assert run("copilot", "stop", {}) == {}, "missing ids fail open instead of looping"
        # A turn that already wrote the tree after its last code edit needs no reminder.
        transcript = Path(temporary) / "transcript.jsonl"

        def claude_turn(*names, command="kt rewrite local:x.md HASH body", dry_run=False):
            entries = [{"type": "user", "message": {"role": "user", "content": "earlier task"}},
                       {"type": "assistant", "message": {"content": [{"type": "tool_use", "name": "mcp__knowledgetrees__add", "input": {}}]}},
                       {"type": "user", "message": {"role": "user", "content": "current task"}}]
            for name in names:
                args = {"command": command} if name == "Bash" else {"dry_run": dry_run}
                entries.append({"type": "assistant", "message": {"content": [{"type": "tool_use", "name": name, "input": args}]}})
                entries.append({"type": "user", "message": {"role": "user", "content": [{"type": "tool_result", "content": "ok"}]}})
            transcript.write_text("\n".join(map(json.dumps, entries)) + "\n")
            return run("claude", "stop", {"session_id": "claude-transcript", "stop_hook_active": False, "transcript_path": str(transcript)})
        assert claude_turn("Edit", "mcp__knowledgetrees__rewrite") == {}
        assert claude_turn("Edit", "Bash", "Read") == {}, "shell kt writes count and reads do not undo them"
        assert reminded(claude_turn("Bash", command="kt rm local:x.md --expect HASH --dry-run"))
        assert reminded(claude_turn("mcp__knowledgetrees__rewrite", dry_run=True))
        assert reminded(claude_turn("mcp__knowledgetrees__rewrite", "Write")), "code edits after the tree write"
        assert reminded(claude_turn()), "direction-only turns still get a reminder"
        assert reminded(run("claude", "stop", {"session_id": "claude-transcript", "stop_hook_active": False,
                                               "transcript_path": str(Path(temporary) / "missing.jsonl")}))

        def codex_turn(*inputs):
            entries = [{"type": "event_msg", "payload": {"type": "task_started"}}]
            entries += [{"type": "response_item", "payload": {"type": "custom_tool_call", "name": "exec", "input": text}} for text in inputs]
            transcript.write_text("\n".join(map(json.dumps, entries)) + "\n")
            return run("codex", "stop", {"session_id": "codex-transcript", "stop_hook_active": False, "transcript_path": str(transcript)})
        assert codex_turn("*** Begin Patch", '{"method":"tools/call","params":{"name":"mcp__knowledgetrees__rewrite"}}') == {}
        assert reminded(codex_turn('{"name":"mcp__knowledgetrees__rewrite"}', "apply_patch <<EOF"))
        assert reminded(codex_turn("ls kt_rewriter_notes")), "only exact kt tool names count"
        assert reminded(codex_turn('{"method":"tools/call","params":{"name":"mcp__knowledgetrees__rewrite","arguments":{"dry_run":true}}}'))
        for preview in (True, False):
            transcript.write_text("\n".join(map(json.dumps, [
                {"type": "event_msg", "payload": {"type": "task_started"}},
                {"type": "response_item", "payload": {"type": "function_call",
                 "name": "mcp__knowledgetrees__add",
                 "arguments": json.dumps({"dry_run": preview, "answer": "Use apply_patch."})}},
            ])) + "\n")
            result = run("codex", "stop", {"session_id": "codex-direct", "stop_hook_active": False,
                                           "transcript_path": str(transcript)})
            assert reminded(result) == preview
            for namespace in ("mcp__knowledgetrees", "mcp__other"):
                transcript.write_text("\n".join(map(json.dumps, [
                    {"type": "event_msg", "payload": {"type": "task_started"}},
                    {"type": "response_item", "payload": {"type": "function_call",
                     "namespace": namespace, "name": "add", "arguments": json.dumps({"dry_run": preview})}},
                ])) + "\n")
                assert reminded(run("codex", "stop", {"session_id": "split", "stop_hook_active": False,
                    "transcript_path": str(transcript)})) == (preview or namespace == "mcp__other")
            events = [{"type": "user.message"}, {"type": "tool.execution_start",
                       "data": {"toolName": "knowledgetrees-add", "arguments": {"dry_run": preview}}},
                      {"type": "assistant.turn_start"}]
            for extra in ([], [{"type": "user.message"}], [{"type": "session.shutdown"}],
                          [{"type": "tool.execution_start", "data": {"toolName": "edit"}}]):
                transcript.write_text("\n".join(map(json.dumps, events + extra)) + "\n")
                assert reminded(run("copilot", "stop", {"sessionId": "copilot-direct",
                    "stop_hook_active": False, "transcriptPath": str(transcript)})) == (preview or bool(extra))
        write = {"name": "knowledgetrees_rewrite", "input": {"answer": "Use apply_patch and dry_run: true."}}
        preview = {"name": "knowledgetrees_mv", "input": {"dry_run": True}}
        search = {"name": "grep", "input": {"pattern": "knowledgetrees.add or kt rewrite"}}
        for index, (calls, expected) in enumerate([
            ([search], True), ([preview], True), ([write, preview], False),
            ([write, {"name": "patch"}, preview], True),
            ([write, {"name": "knowledgetrees_grep", "input": {"pattern": "apply_patch"}}], False),
        ]):
            assert reminded(run("opencode", "stop", {"sessionID": f"oc-classify-{index}", "tools": calls})) == expected
        assert run("opencode", "stop", {"sessionID": "oc-tools", "tools": [{"name": "edit"}, {"name": "knowledgetrees_rewrite"}]}) == {}
        del env["KT_HOOK_MAINTENANCE_INTERVAL"]
        assert run("codex", "after", {"session_id": "silent", "tool_response": ""}) == {}
        assert run("codex", "after", {}) == {}, "missing ids fail open, never mix sessions"
        with ThreadPoolExecutor(max_workers=4) as workers:
            list(workers.map(lambda number: run("codex", "after", {
                "session_id": "concurrent", "tool_use_id": str(number), "tool_response": {"exit_code": 0}}), range(12)))
        assert (state / "hooks.sqlite3").stat().st_mode & 0o777 == 0o600
        with sqlite3.connect(state / "hooks.sqlite3") as connection:
            key = hashlib.sha256(b"codex:concurrent").hexdigest()
            assert connection.execute("SELECT calls FROM sessions WHERE key = ?", (key,)).fetchone()[0] == 12
            rows = repr(connection.execute("SELECT * FROM sessions").fetchall())
            rows += repr(connection.execute("SELECT * FROM events").fetchall())
        assert "session-one" not in rows and "ordinary task" not in rows and "failed-shell" not in rows
    print("hook integration checks passed")


if __name__ == "__main__":
    main()
