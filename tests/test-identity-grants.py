#!/usr/bin/env python3
"""Tests for per-identity root grants and on-demand lookup cleanliness."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

KT = Path(__file__).resolve().parents[1] / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt-identity-grants-") as tmp:
        base = Path(tmp)
        global_root = base / "global"
        local_dir = base / "workspace"
        work_tree = base / "work/.knowledge"
        ref_tree = base / "reference/.knowledge"
        secret_tree = base / "secret/.knowledge"
        for d in (global_root, local_dir / ".knowledge", work_tree, ref_tree, secret_tree):
            (d / "where/am").mkdir(parents=True, exist_ok=True)
            (d / "what/is").mkdir(parents=True, exist_ok=True)
        (global_root / "where/am/i.md").write_text("Global orientation.\n")
        (local_dir / ".knowledge/where/am/i.md").write_text("Workspace orientation.\n")
        (work_tree / "what/is/alpha.md").write_text("Work alpha token UNIQUEWORKALPHA.\n")
        (ref_tree / "what/is/beta.md").write_text("Reference beta token UNIQUEREFBETA.\n")
        (secret_tree / "what/is/gamma.md").write_text("Secret gamma token UNIQUESECRETGAMMA.\n")

        config_path = base / "roots.json"
        config_path.write_text(json.dumps({
            "roots": {
                "work": {"path": str(work_tree), "access": "ask"},
                "ref": {"path": str(ref_tree), "access": "ask"},
                "secret": {"path": str(secret_tree), "access": "force-private"},
            },
            "projects": {},
            "actors": {
                "cointel_pro": {
                    "default": "ask",
                    "roots": {
                        str(work_tree): "allow",
                        str(ref_tree): "allow-on-demand",
                        str(secret_tree): "allow",  # force-private MUST still win!
                    },
                },
                "cointel_amateur": {
                    "default": "ask",
                    "roots": {
                        str(work_tree): "deny",
                        str(ref_tree): "allow-on-demand",
                    },
                },
            },
        }))

        def run(*args, actor):
            env = {**os.environ, "KT_GLOBAL_ROOT": str(global_root), "KT_CONFIG": str(config_path), "KT_ACTOR": actor}
            return subprocess.run([str(KT), *args], cwd=local_dir, env=env, capture_output=True, text=True)

        # 1. cointel_pro sees work in default find, does NOT get noise from on-demand ref in default find!
        r_work = run("find", "UNIQUEWORKALPHA", actor="cointel_pro")
        assert r_work.returncode == 0 and "what/is/alpha.md" in r_work.stdout, r_work.stdout + r_work.stderr

        r_ref_default = run("find", "UNIQUEREFBETA", actor="cointel_pro")
        assert "what/is/beta.md" not in r_ref_default.stdout, f"on-demand root leaked into default find: {r_ref_default.stdout}"

        # 2. Explicit read of on-demand ref succeeds cleanly without prompting!
        r_ref_open = run("open", "ref:what/is/beta.md", actor="cointel_pro")
        assert r_ref_open.returncode == 0 and "UNIQUEREFBETA" in r_ref_open.stdout, r_ref_open.stdout + r_ref_open.stderr
        assert run("grep", "UNIQUEREFBETA", actor="cointel_pro").returncode == 1
        scoped = run("grep", "--root", "ref", "-l", "token", actor="cointel_pro")
        assert scoped.returncode == 0 and scoped.stdout.strip() == f"{ref_tree}:what/is/beta.md"
        ranked = run("find", "--root", "ref", "UNIQUEREFBETA", actor="cointel_pro")
        assert ranked.returncode == 0 and f"{ref_tree}:what/is/beta.md" in ranked.stdout
        for name, actor in (("work", "cointel_amateur"), ("secret", "cointel_pro")):
            ranked = run("find", "--root", name, "token", actor=actor)
            assert ranked.returncode != 0 and not ranked.stdout and "UNIQUE" not in ranked.stderr
            blocked = run("grep", "--root", name, "token", actor=actor)
            assert blocked.returncode != 0 and not blocked.stdout
            assert "UNIQUE" not in blocked.stderr

        # 3. force-private still beats per-identity allow!
        r_secret = run("open", "secret:what/is/gamma.md", actor="cointel_pro")
        assert r_secret.returncode != 0, "force-private must beat actor allow"

        # 4. cointel_amateur is explicitly denied work, but can explicitly open on-demand ref!
        r_am_work = run("open", "work:what/is/alpha.md", actor="cointel_amateur")
        assert r_am_work.returncode != 0, "per-identity deny must block work"
        r_am_ref = run("open", "ref:what/is/beta.md", actor="cointel_amateur")
        assert r_am_ref.returncode == 0 and "UNIQUEREFBETA" in r_am_ref.stdout, r_am_ref.stdout + r_am_ref.stderr

        # 5. Inspecting actor prints per-root grants cleanly
        r_show = run("actor", "cointel_pro", actor="cointel_pro")
        assert r_show.returncode == 0 and "allow-on-demand" in r_show.stdout, r_show.stdout

        print("per-identity root grants and on-demand cleanliness checks passed")


if __name__ == "__main__":
    main()
