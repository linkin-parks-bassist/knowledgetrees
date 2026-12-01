#!/usr/bin/env python3
"""Access grant lifecycle: why a root is readable, revocation, and stale-approval pruning; no models."""
import json
import os
from pathlib import Path
import pty
import shutil
import subprocess
import tempfile

REPOSITORY = Path(__file__).resolve().parents[1]
KT = REPOSITORY / "tools/kt"
SERVER = KT.with_name("kt-mcp")


def main():
    with tempfile.TemporaryDirectory(prefix="kt grants test ") as temporary:
        base = Path(temporary)
        global_root = base / "global"
        (global_root / "how").mkdir(parents=True)
        project = base / "project"
        (project / ".knowledge").mkdir(parents=True)
        sub = project / "sub"
        sub.mkdir()
        trees = {}
        for name in ("vault", "everywhere", "locked", "hidden", "temp", "unmounted"):
            trees[name] = base / name
            (trees[name] / "how").mkdir(parents=True)
            (trees[name] / "how" / "x.md").write_text(f"---\nstatus: green\n---\n\nTOKEN-{name}\n")
        config_path = base / "config.json"

        def write_config(projects=None, **extra):
            config_path.write_text(json.dumps({"roots": {
                "global": {"path": str(global_root), "access": "allow"},
                "vault": {"path": str(trees["vault"]), "access": "ask"},
                "everywhere": {"path": str(trees["everywhere"]), "access": "allow"},
                "locked": {"path": str(trees["locked"]), "access": "deny"},
                "hidden": {"path": str(trees["hidden"]), "access": "force-private"},
                "temp": {"path": str(trees["temp"]), "access": "allow"},
                "unmounted": {"path": str(trees["unmounted"]), "access": "ask"},
                **extra.get("roots", {})}, "projects": projects or {}}))

        def config():
            return json.loads(config_path.read_text())

        env = {**os.environ, "KT_GLOBAL_ROOT": str(global_root), "KT_CONFIG": str(config_path),
               "KT_ACCESS_STATE_DIR": str(base / "state")}
        env.pop("KT_SESSION_ID", None)
        env.pop("CODEX_THREAD_ID", None)
        env.pop("OPENCODE_SESSION_ID", None)

        def kt(*arguments, expected=0, cwd=project):
            result = subprocess.run([str(KT), *arguments], cwd=cwd, env=env, text=True,
                                    capture_output=True)
            assert result.returncode == expected, (arguments, result.returncode, result.stdout, result.stderr)
            return result

        def access_tty(*arguments, cwd=project, response="y", expected=0):
            """Run an interactive access command through a pseudo-terminal."""
            master, slave = pty.openpty()
            try:
                os.write(master, (response if response.endswith("\n") else response + "\n").encode())
                result = subprocess.run([str(KT), *arguments], cwd=cwd, env=env, stdin=slave,
                                        capture_output=True, text=True)
            finally:
                os.close(slave)
                os.close(master)
            assert result.returncode == expected, (arguments, result.returncode, result.stdout, result.stderr)
            return result.stdout + result.stderr

        def revoke(name, scope="project", cwd=project, expected=0):
            return access_tty("access", str(trees[name]), "revoke", "--scope", scope,
                              cwd=cwd, expected=expected)

        def policy(name, cwd=project):
            fields = kt("grants", str(trees[name]), cwd=cwd).stdout.strip().split("\t")
            assert len(fields) >= 3, fields
            return fields[1], fields[2]

        def mcp_session():
            process = subprocess.Popen([str(SERVER)], cwd=project, env=env, text=True,
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE)
            def send(message):
                process.stdin.write(json.dumps(message) + "\n")
                process.stdin.flush()
            def receive():
                return json.loads(process.stdout.readline())
            send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                  "params": {"protocolVersion": "2025-06-18", "capabilities": {"elicitation": {}}}})
            assert receive()["id"] == 1
            send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            return process, send, receive

        # ---- kt grants explains why each root is (not) readable
        write_config({str(project): {str(trees["vault"]): "allow"}})
        rows = {line.split("\t")[0]: line.split("\t") for line in kt("grants").stdout.splitlines()}
        assert rows["local"][1:3] == ["allow", "local tree"]
        assert rows["global"][2] == "allowed everywhere"
        assert rows[str(trees["vault"])][1:3] == ["allow", "project grant"]
        assert rows[str(trees["locked"])][1] == "deny" and rows[str(trees["locked"])][3] == "(restricted)"
        assert rows[str(trees["unmounted"])][1] == "ask"
        assert str(trees["hidden"]) not in kt("grants").stdout, "force-private roots are not listed"
        assert kt("grants", str(trees["hidden"])).stdout.strip() == "force-private"
        assert rows[str(trees["vault"])][3] == str(trees["vault"]), "an allowed root shows its path"
        kt("grants", "relative/path", expected=2)

        # Subdirectory inheritance is explained, not hidden.
        write_config({str(project): {str(trees["vault"]): {"access": "allow", "subdirectories": True}}})
        inherited = kt("grants", str(trees["vault"]), cwd=sub).stdout
        assert "project grant including subdirectories" in inherited and f"granted for {project}" in inherited
        assert kt("grants", str(trees["vault"]), cwd=base).stdout.split("\t")[1] == "ask", "a grant does not leak outside the project"

        # ---- revocation: the CLI needs a terminal for confirmation
        kt("access", str(trees["vault"]), "revoke", expected=3)
        # exact-directory grant is removed
        write_config({str(project): {str(trees["vault"]): "allow"}})
        assert policy("vault")[:2] == ("allow", "project grant")
        message = revoke("vault")
        assert "requires approval again in this project" in message
        assert policy("vault")[0] == "ask" and str(project) not in config()["projects"]
        # a preview edits only the given copy: the user is shown the effect, the
        # saved configuration is untouched until the same revocation is authorized.
        write_config({str(project): {str(trees["vault"]): "allow"}})
        before_preview = config_path.read_bytes()
        process, send, receive = mcp_session()
        send({"jsonrpc": "2.0", "id": 10, "method": "tools/call",
              "params": {"name": "access_revoke",
                         "arguments": {"root": str(trees["vault"]), "scope": "all"}}})
        prompt = receive()
        assert prompt["method"] == "elicitation/create"
        assert "Effect: Access to that root now requires approval again, in every project." in prompt["params"]["message"]
        assert config_path.read_bytes() == before_preview, "a preview must not edit the saved configuration"
        assert str(trees["vault"]) in config()["projects"][str(project)]
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "decline"}})
        outcome = receive()
        assert "did not confirm" in outcome["result"]["content"][0]["text"]
        assert config_path.read_bytes() == before_preview
        pending = outcome["result"]["structuredContent"]["pending"]["request_id"]
        send({"jsonrpc": "2.0", "id": 11, "method": "tools/call",
              "params": {"name": "access_revoke",
                         "arguments": {"root": str(trees["vault"]), "scope": "all",
                                       "request_id": pending}}})
        applied = receive()
        assert "Completed the user's explicit authorization." in applied["result"]["content"][0]["text"]
        assert config()["projects"] == {} and config()["roots"]["vault"]["access"] == "ask"
        process.stdin.close()
        assert process.wait(timeout=10) == 0
        # "allowed everywhere" is overridden for this project only
        write_config()
        assert policy("everywhere")[:2] == ("allow", "allowed everywhere")
        revoke("everywhere")
        assert config()["projects"][str(project)][str(trees["everywhere"])] == "ask"
        assert policy("everywhere")[0] == "ask" and policy("everywhere", cwd=base)[0] == "allow"
        assert policy("everywhere")[1] == "project grant"
        # everywhere: policy back to ask, and every project grant for the root is dropped
        write_config({str(project): {str(trees["vault"]): "allow"}, str(sub): {str(trees["vault"]): "allow"}})
        message = revoke("vault", scope="all")
        assert "every project" in message and config()["projects"] == {}
        assert config()["roots"]["vault"]["access"] == "ask"
        write_config()
        revoke("everywhere", scope="all")
        assert config()["roots"]["everywhere"]["access"] == "ask"
        # inherited grants are revoked at the project that made them
        write_config({str(project): {str(trees["vault"]): {"access": "allow", "subdirectories": True}}})
        message = revoke("vault", cwd=sub)
        assert f"the grant was made for {project} and its subdirectories" in message and policy("vault", cwd=sub)[0] == "ask"
        # not currently readable: nothing to do
        write_config()
        assert "nothing to revoke" in revoke("unmounted")
        # refusals
        refusal = revoke("hidden", expected=2)
        assert "unavailable" in refusal and config()["roots"]["hidden"]["access"] == "force-private"
        refusal = access_tty("access", str(project / ".knowledge"), "revoke", expected=2)
        assert "local tree" in refusal
        bypass = config()
        bypass["dangerously_skip_permissions"] = True
        config_path.write_text(json.dumps(bypass))
        refusal = revoke("vault", expected=2)
        assert "permissions --reset" in refusal

        # ---- stale approvals never follow a recreated tree
        write_config({str(project): {str(trees["vault"]): "allow"},
                      str(base / "gone-project"): {str(trees["vault"]): "allow"}})
        (base / "gone-project").mkdir()
        result = kt("roots")
        assert "stale access approval" not in result.stderr, "nothing is stale while the trees exist"
        shutil.rmtree(base / "gone-project")
        result = kt("roots")
        assert "removed 1 stale access approval" in result.stderr
        assert list(config()["projects"]) == [str(project)]
        shutil.rmtree(trees["vault"])
        result = kt("roots")
        assert "removed 1 stale access approval" in result.stderr and config()["projects"] == {}
        (trees["vault"] / "how").mkdir(parents=True)
        (trees["vault"] / "how" / "x.md").write_text("---\nstatus: green\n---\n\nRECREATED-DIFFERENT-TREE\n")
        assert "RECREATED-DIFFERENT-TREE" not in kt("grep", "RECREATED-DIFFERENT-TREE", expected=1).stdout, \
            "a recreated tree needs a fresh approval"
        assert kt("roots").stderr == "", "pruning is quiet when there is nothing to prune"

        # a registered root that was allowed everywhere is dropped when its tree disappears
        shutil.rmtree(trees["temp"])
        assert "removed 1 stale access approval" in kt("roots").stderr
        assert "temp" not in config()["roots"]
        (trees["temp"] / "how").mkdir(parents=True)
        (trees["temp"] / "how" / "x.md").write_text("---\nstatus: green\n---\n\nRECREATED-TEMP\n")
        kt("grep", "RECREATED-TEMP", expected=1)

        # auto-named (root-<hash>) ask registrations name nothing but a dead path, so they go; user-named ones stay
        ghost = base / "ghost"
        (ghost / "how").mkdir(parents=True)
        cfg = config()
        cfg["roots"]["root-0123456789ab"] = {"path": str(ghost), "access": "ask"}
        config_path.write_text(json.dumps(cfg))
        assert kt("roots").stderr == "", "nothing is pruned while the tree exists"
        shutil.rmtree(ghost)
        assert "removed 1 stale access approval" in kt("roots").stderr
        assert "root-0123456789ab" not in config()["roots"] and "unmounted" in config()["roots"]

        # deny, ask, force-private registrations and the global entry survive a missing tree
        shutil.rmtree(trees["locked"])
        shutil.rmtree(trees["hidden"])
        shutil.rmtree(trees["unmounted"])
        assert kt("roots").stderr == ""
        assert {"locked", "hidden", "unmounted", "global"} <= set(config()["roots"])
        listing = kt("grants").stdout
        assert "TREE MISSING" in listing and str(trees["locked"]) in listing
        (trees["hidden"] / "how").mkdir(parents=True)
        assert str(trees["hidden"]) not in kt("grants").stdout, "a recreated force-private tree stays private"

        # a missing registered root can be removed by naming its label or its old path
        assert not trees["locked"].is_dir()
        assert "Removed the registration" in revoke("locked", scope="all")
        assert "locked" not in config()["roots"]
        # an unrelated missing path is still an error
        kt("grants", str(base / "never-existed"), expected=2)
        kt("access", str(base / "never-existed"), expected=2)

        # A corrupt access file is a clean error (no traceback, nothing pruned or rewritten); help still works.
        config_path.write_text("{broken")
        broken = kt("roots", expected=2)
        assert "Traceback" not in broken.stderr and config_path.read_text() == "{broken"
        assert "usage" in kt("--help").stdout.lower()
    print("access grant lifecycle checks passed")


if __name__ == "__main__":
    main()
