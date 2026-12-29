#!/usr/bin/env python3
"""MCP server protocol and structured-edit tests; no models."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

REPOSITORY = Path(__file__).resolve().parents[1]
SERVER = REPOSITORY / "tools/kt-mcp"
PROTOCOL = "2025-06-18"
KT = REPOSITORY / "tools/kt"


def main():
    with tempfile.TemporaryDirectory(prefix="kt mcp test ") as temporary:
        root = Path(temporary)
        global_root = root / "global"
        global_root.mkdir()
        (global_root / "how/to/use").mkdir(parents=True)
        (global_root / "how/to/use/knowledgetrees.md").write_text("Canonical procedure fixture.\n")
        vaults = {}
        for name in ("vault", "vault2", "vault3", "locked", "hidden", "extra"):
            vaults[name] = root / name
            (vaults[name] / "how/to").mkdir(parents=True)
            (vaults[name] / "how/to/read.md").write_text(f"---\nstatus: green\n---\n\nSECRET-{name} lives here.\n")
        policies = {"vault": "ask", "vault2": "ask", "vault3": "ask", "locked": "deny", "hidden": "force-private", "extra": "ask"}
        (root / "config.json").write_text(json.dumps({"roots": {
            "global": {"path": str(global_root), "access": "allow"},
            **{name: {"path": str(vaults[name]), "access": access} for name, access in policies.items()}}, "projects": {}}))
        project = root / "project"
        (project / ".knowledge").mkdir(parents=True)
        env = {**os.environ, "KT_GLOBAL_ROOT": str(global_root), "KT_CONFIG": str(root / "config.json"),
               "KT_MCP_CLI": str(KT), "KT_REWRITE_STATE_DIR": str(root / "rewrite-state")}
        subprocess.run([str(KT), "add", "what is the fixture", "Alpha line.\nBeta line.\nBeta line.\n"],
                       cwd=project, env=env, check=True, capture_output=True)
        address = "local:what/is/the/fixture.md"
        base_extra = vaults["extra"]

        server = subprocess.Popen([str(SERVER)], cwd=project, env=env, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        counter = iter(range(1, 1000))

        def rpc(method, params=None, notify=False):
            message = {"jsonrpc": "2.0", "method": method, **({"params": params} if params is not None else {})}
            if not notify:
                message["id"] = next(counter)
            server.stdin.write(json.dumps(message) + "\n")
            server.stdin.flush()
            return None if notify else json.loads(server.stdout.readline())

        def tool(tool_name, **arguments):
            result = rpc("tools/call", {"name": tool_name, "arguments": arguments})["result"]
            return result["isError"], result["content"][0]["text"]

        initialized = rpc("initialize", {"protocolVersion": "2025-03-26", "capabilities": {}})
        assert initialized["result"]["protocolVersion"] == "2025-03-26"
        assert "tools" in initialized["result"]["capabilities"]
        assert rpc("notifications/initialized", notify=True) is None
        # CLI-owned growth friction surfaces as MCP errors without adding undo history.
        growth_leaf = project / ".knowledge/growth.md"
        growth_leaf.write_text(" ".join(["current"] * 1000) + "\n")
        growth_revision = hashlib.sha256(growth_leaf.read_bytes()).hexdigest()
        growth_answer = " ".join(["current"] * 1001) + "\n"
        for attempt in (1, 2):
            error, text = tool("rewrite", address="local:growth.md", revision=growth_revision,
                               answer=growth_answer)
            assert error and f"{attempt} of 2" in text and "log-shaped" in text
            assert hashlib.sha256(growth_leaf.read_bytes()).hexdigest() == growth_revision
        error, text = tool("undo", address="local:growth.md")
        assert error and "nothing to undo" in text
        error, text = tool("rewrite", address="local:growth.md", revision=growth_revision,
                           answer=growth_answer)
        assert not error and "Revision:" in text
        error, text = tool("undo", address="local:growth.md")
        assert not error and len(growth_leaf.read_text().split("---\n\n", 1)[1].split()) == 1000
        # An answer cannot smuggle the CLI-only --force flag past the growth guard.
        growth_leaf.write_text(" ".join(["current"] * 1000) + "\n")
        growth_revision = hashlib.sha256(growth_leaf.read_bytes()).hexdigest()
        error, text = tool("rewrite", address="local:growth.md", revision=growth_revision,
                           answer="--force " + " ".join(["current"] * 1001))
        assert error and "1 of 2" in text
        growth_leaf.unlink()
        assert rpc("ping")["result"] == {}
        names = {t["name"] for t in rpc("tools/list")["result"]["tools"]}
        assert names == {"info", "lookup", "find", "grep", "read", "rewrite", "undo",
                         "add", "rm", "mv", "combine", "init", "renew", "dict", "roots",
                         "register", "prove", "status", "audit", "access_status", "access_request",
                         "access_confirm", "access_revoke"}
        listed = {t["name"]: t for t in rpc("tools/list")["result"]["tools"]}
        for name, definition in listed.items():
            hints = definition["annotations"]
            assert definition["inputSchema"]["additionalProperties"] is True, name
            assert set(hints) >= {"readOnlyHint", "destructiveHint", "idempotentHint", "openWorldHint"} and not hints["openWorldHint"], name
        for name in ("lookup", "find", "grep", "read", "dict", "roots", "status", "audit", "access_status"):
            assert listed[name]["annotations"]["readOnlyHint"] and not listed[name]["annotations"]["destructiveHint"], name
        assert "scheduling" in listed["audit"]["description"]
        for name in ("rewrite", "undo", "rm", "mv", "combine"):
            assert not listed[name]["annotations"]["readOnlyHint"] and listed[name]["annotations"]["destructiveHint"], name
        assert not listed["renew"]["annotations"]["destructiveHint"] and not listed["renew"]["annotations"]["readOnlyHint"]
        assert not listed["add"]["annotations"]["destructiveHint"] and not listed["add"]["annotations"]["readOnlyHint"]
        assert not listed["init"]["annotations"]["destructiveHint"] and not listed["init"]["annotations"]["readOnlyHint"]
        assert set(listed["init"]["inputSchema"]["properties"]) == {"orientation", "project"}
        assert not listed["register"]["annotations"]["destructiveHint"] and not listed["register"]["annotations"]["readOnlyHint"]
        assert set(listed["read"]["inputSchema"]["properties"]) == {"address", "raw", "refs", "refs_budget"}, "whole reads select only source/rendering and reference expansion"
        assert set(listed["lookup"]["inputSchema"]["properties"]) == {"question", "scope", "root"}, "lookup scopes like find and grep"
        assert "instructions" in initialized["result"] and "knowledgetrees.access_request" in initialized["result"]["instructions"]
        assert "knowledgetrees.renew" in initialized["result"]["instructions"] and "shell" in initialized["result"]["instructions"]
        assert "priority-one incident" in initialized["result"]["instructions"]
        assert "startup with no user task" in initialized["result"]["instructions"]
        assert "explicitly permits ignoring that specific status" in initialized["result"]["instructions"]
        assert "grant yourself access" in initialized["result"]["instructions"]
        for guidance in (initialized["result"]["instructions"], listed["access_request"]["description"], listed["access_confirm"]["description"]):
            assert "identity-owned access" in guidance and "actor policy" in guidance
        instructions = initialized["result"]["instructions"]
        assert "Tool signatures (" in instructions
        def startup(*args):
            return subprocess.check_output([KT, "--lean", "info", *args], cwd=project, env=env, text=True)

        plain = startup("--no-prove")
        guide = instructions[instructions.index("Tool signatures ("):]
        assert "Tool signatures (" not in plain
        expanded = startup("--no-prove", "--tool-args")
        assert expanded == plain + "\n" + guide + "\n"
        assert json.loads(startup("--tool-args", "--json", "--no-prove"))["text"] == expanded
        proved = startup("--tool-args")
        assert proved.index(guide) < proved.index("=== kt prove")
        assert len(guide.splitlines()) == len(listed) + 1
        for name, definition in listed.items():
            line = next((entry for entry in instructions.splitlines() if entry.startswith(f"- {name}(")), None)
            assert line is not None, f"missing signature for {name}"
            schema = definition["inputSchema"]
            keys = line.split("(", 1)[1].split(")", 1)[0].strip("{}")
            assert set(keys.split(", ") if keys else []) == {
                key if key in schema.get("required", []) else key + "?"
                for key in schema["properties"]
            }
        assert "key is terms, not query" in instructions and "key is pattern, not query" in instructions
        assert "question is natural language" in instructions
        assert "direct, unambiguous instruction" in listed["access_confirm"]["description"]
        assert not [n for n, t in listed.items() if len(json.dumps(t)) > 1800], "tool schemas must stay compact"
        assert rpc("nope")["error"]["code"] == -32601
        server.stdin.write("{broken\n")
        server.stdin.flush()
        assert json.loads(server.stdout.readline())["error"]["code"] == -32700

        error, text = tool("renew", address=address)
        assert error and "read this leaf first" in text, "renewal needs a read in this session"
        error, text = tool("read", address=address)
        assert not error and "Alpha line." in text and "status:" not in text and "revised_at" not in text
        revision = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        assert text.count("Revision:") == 1
        leaf = project / ".knowledge/what/is/the/fixture.md"
        inode = leaf.stat().st_ino

        def latest():
            error, text = tool("read", address=address)
            assert not error, text
            return re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)

        error, text = tool("rewrite", address=address, revision=revision,
                           answer="Alpha line.\nBeta line.\nBeta line.\n", dry_run=True)
        assert not error and text == "No change." and "revised_at" not in text
        error, text = tool("rewrite", address=address, revision="bad", answer="No.")
        assert error and "64-character" in text
        error, text = tool("rewrite", address=address, revision=revision,
                           answer="Omega line.\nBeta line.\nBeta line.\n", dry_run=True)
        assert not error and "+Omega line." in text and "Omega" not in leaf.read_text() and "revised_at" not in text

        error, text = tool("rewrite", address=address, revision=revision, answer="Omega line.\nBeta line.\nBeta line.\n")
        assert not error and "+Omega line." in text and "revised_at" not in text
        assert "Omega line.\nBeta line." in leaf.read_text() and leaf.stat().st_ino == inode
        assert 'status: green' in leaf.read_text(), "a rewrite keeps the leaf's status"
        committed = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        assert committed == hashlib.sha256(leaf.read_bytes()).hexdigest()
        error, text = tool("rewrite", address=address, revision=committed,
                           answer="Omega line.\nBeta line.\nBeta line.\n", expires_every="3 weeks")
        assert not error and "lifecycle metadata changed" in text and 'expires_every: "3 weeks"' in leaf.read_text()
        committed = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("rewrite", address=address, revision=committed,
                           answer="Omega line.\nBeta line.\nBeta line.\n", no_expiry=True)
        assert not error and "expires_every:" not in leaf.read_text()
        committed = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("rewrite", address=address, revision=committed, answer="Chained answer.")
        assert not error, text
        chained = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("rewrite", address=address, revision=chained, answer="Chained answer.")
        assert not error and text == f"No change.\n\nRevision: {chained}\n", text
        error, text = tool("renew", address=address)
        assert not error, text
        error, text = tool("rewrite", address=address, revision=revision, answer="Stale overwrite.")
        assert error and "stale" in text and "Stale overwrite" not in leaf.read_text()

        def external_edit(new_body):
            """A change made outside this server (another agent, the shell)."""
            digest = subprocess.run([str(KT), "open", address], cwd=project, env=env, capture_output=True,
                                    text=True).stderr.split()[-1]
            subprocess.run([str(KT), "rewrite", address, digest, new_body], cwd=project, env=env, check=True)
        seen = latest()
        external_edit("External body.\nBeta line.\nBeta line.\n")
        error, text = tool("rewrite", address=address, revision=seen, answer="Clobber.")
        assert error and "stale" in text and "External body." in leaf.read_text()
        error, text = tool("rewrite", address=address, revision=latest(), answer="Whole new body.")
        assert not error and "Whole new body." in leaf.read_text() and "External" not in leaf.read_text()
        assert leaf.read_text().startswith("---\n"), "front matter survives"
        error, text = tool("read", address="local:no/such/leaf.md")
        assert error
        error, text = tool("init")
        assert error and "exists" in text.lower(), "init refuses an existing tree"
        error, text = tool("add", question="what is movable", answer="Move me.", scope="local")
        assert not error
        error, text = tool("read", address="local:what/is/movabl.md")
        assert error and "local:what/is/movable.md" in text, text
        assert "Move me." not in text and "Revision:" not in text
        error, text = tool("read", address="local:what/is/movable.md")
        move_revision = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("mv", source="local:what/is/movable.md", destination="local:what/is/moved.md",
                           revision=move_revision, dry_run=True)
        assert not error and (project / ".knowledge/what/is/movable.md").exists()
        error, text = tool("mv", source="local:what/is/movable.md", destination="local:what/is/moved.md",
                           revision=move_revision)
        assert not error and (project / ".knowledge/what/is/moved.md").exists()
        error, text = tool("read", address="local:what/is/movabl.md")
        assert error and "movable.md" not in text, text
        error, text = tool("read", address="local:what/is/moved.md")
        remove_revision = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("rm", address="local:what/is/moved.md", revision=remove_revision, dry_run=True)
        assert not error and (project / ".knowledge/what/is/moved.md").exists()
        error, text = tool("rm", address="local:what/is/moved.md", revision=remove_revision)
        assert not error and not (project / ".knowledge/what/is/moved.md").exists()
        # refs=N appends whole referenced leaves after the answer; the final Revision stays the read leaf's own.
        error, text = tool("add", question="what is cited", answer="CITED BODY.", scope="local")
        error, text = tool("add", question="what is citing", answer="See `what/is/cited.md`.", scope="local")
        error, text = tool("read", address="local:what/is/citing.md")
        assert not error and "CITED BODY." not in text
        error, text = tool("read", address="local:what/is/citing.md", refs=1)
        assert not error and "[Begin reference: local:what/is/cited.md;" in text and "CITED BODY." in text
        citing_revision = hashlib.sha256((project / ".knowledge/what/is/citing.md").read_bytes()).hexdigest()
        assert text.rstrip().endswith(f"Revision: {citing_revision}")
        error, text = tool("read", address="local:what/is/citing.md", refs=1, refs_budget=10)
        assert not error and "CITED BODY." not in text and "Omitted by budget" in text
        error, text = tool("read", address="local:what/is/citing.md", refs=1, raw=True)
        assert error and "raw" in text
        error, text = tool("read", address="local:what/is/citing.md", refs=9)
        assert error

        for question, answer in (("what is combine one", "First answer."), ("what is combine two", "Second answer.")):
            error, text = tool("add", question=question, answer=answer)
            assert not error, text
        combined_sources = []
        for source in ("local:what/is/combine/one.md", "local:what/is/combine/two.md"):
            error, text = tool("read", address=source)
            assert not error, text
            combined_sources.append({"address": source, "revision": re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)})
        combined_path = project / ".knowledge/what/is/combined.md"
        error, text = tool("combine", sources=combined_sources, destination="local:what/is/combined.md", dry_run=True)
        assert not error and "First answer." in text and not combined_path.exists()
        aliased_sources = [combined_sources[0], {"address": "project:what/is/combine/one.md",
                                                "revision": combined_sources[0]["revision"]}]
        error, text = tool("combine", sources=aliased_sources, destination="local:what/is/combined.md", dry_run=True)
        assert error and "duplicates" in text, "aliases of one source must not be combined twice"
        error, text = tool("combine", sources=combined_sources,
                           destination="project:what/is/combine/one.md", dry_run=True)
        assert not error and "First answer." in text, "a destination alias of a source reuses its read revision"
        stale_sources = [dict(item) for item in combined_sources]
        stale_sources[0]["revision"] = "0" * 64
        error, text = tool("combine", sources=stale_sources, destination="local:what/is/combined.md")
        assert error and "stale" in text and not combined_path.exists()
        error, text = tool("combine", sources=combined_sources, destination="local:what/is/combined.md")
        assert not error and combined_path.exists() and "First answer.\n\nSecond answer." in combined_path.read_text()
        assert not (project / ".knowledge/what/is/combine/one.md").exists()

        registered = root / "registered"
        (registered / "where/am").mkdir(parents=True)
        (registered / "where/am/i.md").write_text("Registered fixture.\n")
        response = rpc("tools/call", {"name": "register",
                                      "arguments": {"name": "registered", "path": str(registered)}})["result"]
        assert not response["isError"] and "ask policy" in response["content"][0]["text"]
        assert response["structuredContent"] == {
            "name": "registered", "path": str(registered.resolve()),
            "policy": "ask", "created": True}
        assert json.loads((root / "config.json").read_text())["roots"]["registered"]["access"] == "ask"
        response = rpc("tools/call", {"name": "register",
                                      "arguments": {"name": "registered-alias", "path": str(registered)}})["result"]
        assert not response["isError"]
        # Re-registering a known path adopts the requested name, so the
        # `registered-alias:` qualifier now addresses the root; the stored
        # policy moves with the entry and created stays false.
        assert response["structuredContent"]["name"] == "registered-alias"
        assert response["structuredContent"]["created"] is False
        assert "Registered as 'registered-alias'" in response["content"][0]["text"]
        renamed_roots = json.loads((root / "config.json").read_text())["roots"]
        assert "registered" not in renamed_roots
        assert renamed_roots["registered-alias"] == {
            "path": str(registered.resolve()), "access": "ask"}
        error, text = tool("register", name="relative", path="relative/path")
        assert error and "absolute" in text
        error, text = tool("add", question="what is the global mcp fixture", answer="Global MCP fixture.",
                           root=str(global_root))
        assert not error and (global_root / "what/is/the/global/mcp/fixture.md").exists()
        # Absolute tree addresses remain valid even when discovery displays
        # the same directory as local or global.
        for base, rel in [(global_root, "what/is/the/global/mcp/fixture.md"),
                          (project / ".knowledge", "what/is/the/fixture.md")]:
            absolute = f"{base.resolve()}:{rel}"
            error, text = tool("read", address=absolute)
            assert not error, text
            digest = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
            error, text = tool("rewrite", address=absolute, revision=digest,
                               answer="Preview only.", dry_run=True)
            assert not error and "Preview only." in text, text
        error, text = tool("add", question="what is invalid scope", answer="No.", scope="local",
                           root=str(global_root))
        assert error and "either scope or root" in text
        error, text = tool("prove", root=str(global_root))
        assert not error and "0 brown" in text
        for label, path in (("global", global_root), ("project", project / ".knowledge")):
            error, text = tool("prove", root=label)
            assert not error and "0 brown" in text, text
            assert tool("prove", root=str(path)) == (False, text)
        error, text = tool("prove", root="no-such-tree")
        assert error and "no-such-tree" in text, text
        error, text = tool("prove", root="vault")
        assert error and "access" in text.lower() and "SECRET" not in text, text
        error, text = tool("status", root=str(global_root))
        assert not error and "0 brown" in text
        error, text = tool("prove", scope="global", root=str(global_root))
        assert error and "either scope or root" in text
        assert rpc("tools/call", {"name": "kt_delete", "arguments": {}})["result"]["isError"]

        # Retrieval, creation, and inspection tools wrap the same CLI semantics.
        error, text = tool("lookup", question="what is the fixture")
        assert not error and "Whole new body." in text and text.startswith(f"[{address}]") and "revised_at" not in text
        assert "kt: exact" not in text and re.search(r"^Revision: [a-f0-9]{64}$", text, re.M)
        error, text = tool("lookup", question="-h what is")
        assert error and "must not start" in text
        error, text = tool("lookup", question="Whole new body")
        assert not error and "ranked keyword search" in text and address in text, text
        # Question lookup selects its tree before walking, exactly like find and grep.
        error, text = tool("lookup", question="how to use knowledgetrees", scope="global")
        assert not error and text.startswith("[global:how/to/use/knowledgetrees.md]") \
            and "Canonical procedure fixture." in text, text
        error, text = tool("lookup", question="how to use knowledgetrees", scope="local")
        assert "global:" not in text, "a scoped miss says nothing about other roots"
        error, text = tool("lookup", question="what is the fixture", scope="global")
        assert "Whole new body." not in text and address not in text, text
        error, text = tool("lookup", question="what is the fixture", root=str(global_root))
        assert "Whole new body." not in text and address not in text, text
        error, text = tool("lookup", question="what is the fixture",
                           scope="local", root=str(global_root))
        assert error and "either scope or root" in text, text
        error, text = tool("lookup", question="what is the fixture", scope="vault")
        assert error and "scope must be local or global" in text, text
        error, text = tool("lookup", question="Whole new body", scope="global")
        assert not error and "no_matches" in text and address not in text, text
        error, text = tool("read", path=address)
        assert error and "unknown argument(s)" in text and "address" in text, text
        error, text = tool("rewrite", address=address, answer="Stale.")
        assert error and "missing required argument(s)" in text and "revision" in text, text
        error, text = tool("find", terms="Whole body", limit=2)
        assert not error and "local:what/is/the/fixture.md" in text
        error, text = tool("find", terms="zzzunfindablezzz")
        assert not error and "no_matches" in text and "(exit 1)" in text, "a miss is data, not a tool error"
        error, text = tool("find", terms="--help")
        assert error
        error, text = tool("add", question="how to bake the fixture", answer="- Preheat.\n- Bake.\n", dry_run=True)
        assert not error and "Preheat." in text
        assert not (project / ".knowledge/how/to/bake/the/fixture.md").exists(), "dry run must not write"
        error, text = tool("add", question="how to bake the fixture", answer="- Preheat.\n- Bake.\n")
        created = project / ".knowledge/how/to/bake/the/fixture.md"
        assert not error and created.is_file() and "- Preheat." in created.read_text()
        error, text = tool("add", question="how to bake the fixture", answer="Duplicate.\n")
        assert error, "an existing owner must not be overwritten"
        assert "Preheat" in created.read_text() and "Duplicate" not in created.read_text()
        error, text = tool("add", question="-x how to", answer="a")
        assert error
        error, text = tool("add", question="how to be global", answer="Global answer.\n", scope="global")
        assert not error and (global_root / "how/to/be/global.md").is_file()
        error, text = tool("add", question="how to be sloppy", answer="-")
        assert error
        error, text = tool("add", question="how to nowhere", answer="x", scope="elsewhere")
        assert error
        error, text = tool("dict")
        assert not error and "fixture" in text
        error, text = tool("dict", roots=["local"])
        assert not error and "fixture" in text
        error, text = tool("roots")
        assert not error and str(project / ".knowledge") in text
        before = created.read_text()
        error, text = tool("prove", scope="local")
        assert not error and "0 brown" in text and "0 failed · SUCCESS" in text and created.read_text() == before, "default prove must not stamp"
        error, text = tool("prove", scope="galaxy")
        assert error

        # Presentation newlines must not make an unchanged source look stale to renewal.
        no_newline = project / ".knowledge/no-newline.md"
        no_newline.write_text("No trailing newline.")
        error, text = tool("read", address="local:no-newline.md")
        assert not error
        error, text = tool("renew", address="local:no-newline.md")
        assert not error, text
        no_newline.unlink()

        # Inline rendering never becomes the editable source, undo history, or renewal evidence for a target.
        inline_child = project / ".knowledge/what/is/inline-child.md"
        inline_child.parent.mkdir(parents=True, exist_ok=True)
        inline_child.write_text("---\nstatus: green\n---\n\nIMPORTED CONTENT.\n")
        inline_parent = project / ".knowledge/what/is/inline-parent.md"
        inline_parent.write_text("---\nstatus: green\n---\n\nOwner.\n![[what/is/inline-child.md]]\n")
        inline_address = "local:what/is/inline-parent.md"
        response = rpc("tools/call", {"name": "read", "arguments": {"address": inline_address}})["result"]
        assert not response["isError"]
        structured = response["structuredContent"]
        assert "IMPORTED CONTENT." in response["content"][0]["text"]
        assert "IMPORTED CONTENT." not in structured["source"]
        assert structured["inlines"][0]["address"] == "local:what/is/inline-child.md"
        error, text = tool("renew", address="local:what/is/inline-child.md")
        assert error and "read this leaf first" in text
        error, text = tool("rewrite", address=inline_address, revision=structured["revision"],
                           answer=structured["rendered"])
        assert error and "generated inline regions" in text
        error, text = tool("rewrite", address=inline_address, revision=structured["revision"],
                           answer=structured["source"].replace("Owner.", "Updated owner."))
        assert not error and "IMPORTED CONTENT." not in inline_parent.read_text()
        error, text = tool("undo", address=inline_address)
        assert not error and "Owner." in inline_parent.read_text() and "IMPORTED CONTENT." not in inline_parent.read_text()
        error, text = tool("read", address=inline_address, raw=True)
        assert not error and "![[what/is/inline-child.md]]" in text and "IMPORTED CONTENT." not in text
        response = rpc("tools/call", {"name": "lookup", "arguments": {"question": "what is inline-parent"}})["result"]
        assert not response["isError"] and "IMPORTED CONTENT." in response["content"][0]["text"]
        assert response["structuredContent"]["source"] == structured["source"]
        error, text = tool("mv", source="local:what/is/inline-child.md", destination="local:what/is/inline-renamed.md",
                           revision=hashlib.sha256(inline_child.read_bytes()).hexdigest())
        assert not error and "inline-renamed.md" in inline_parent.read_text()
        inline_parent.unlink()
        (inline_child.parent / "inline-renamed.md").unlink()

        # ---- knowledgetrees.info, knowledgetrees.grep, knowledgetrees.status, ranged reads, multi-edit, undo, JSON find, access status
        bake = "local:how/to/bake/the/fixture.md"
        error, text = tool("read", address=bake)
        assert not error and text.startswith("- Preheat."), "a new leaf reads without any notice"
        error, text = tool("status", scope="local")
        assert not error and bake not in text
        audit_leaf = project / ".knowledge/what/is/audit-fixture.md"
        audit_leaf.parent.mkdir(parents=True, exist_ok=True)
        audit_leaf.write_text("---\nstatus: green\n---\n\n" + "Current on 2026-09-30.\n" * 6)
        canonical_leaf = project / ".knowledge/how/to/use/knowledgetrees.md"
        canonical_leaf.parent.mkdir(parents=True, exist_ok=True)
        canonical_leaf.write_text("word " * 1001 + "2026-09-30 " * 6)
        error, text = tool("audit", scope="local")
        assert not error and "quite-suspect\tlocal:what/is/audit-fixture.md" in text
        assert "local:how/to/use/knowledgetrees.md" not in text
        error, text = tool("status", scope="nowhere")
        assert error
        stale = project / ".knowledge/what/is/stale.md"
        stale.write_text("---\nstatus: green\nrevised_at: '2026-01-01T00:00:00+00:00'\n"
                         "expires_at: '2026-02-01T00:00:00+00:00'\n---\n\nA dated claim.\n")
        stale_address = "local:what/is/stale.md"
        error, text = tool("renew", address=stale_address)
        assert error and "read this leaf first" in text, "renewing attests a read"
        error, text = tool("read", address=stale_address)
        assert not error and text.startswith(f"kt: yellow leaf {stale_address}") and "knowledgetrees.renew" in text and "A dated claim." in text
        assert "status:" not in text and "revised_at" not in text
        error, text = tool("find", terms="dated claim")
        assert not error and f"{stale_address}\t" in text and "\tyellow\t" in text, "find names only non-green statuses"
        stale.write_text(stale.read_text() + "\nA hand tweak.\n")
        error, text = tool("renew", address=stale_address)
        assert error and "changed since you read it" in text, "renewal is refused when the leaf changed after your read"
        error, text = tool("read", address=stale_address)
        assert not error and "A hand tweak." in text
        error, text = tool("renew", address=stale_address)
        assert not error and "Renewed" in text and "checked_at:" in stale.read_text()
        error, text = tool("read", address=stale_address)
        assert not error and text.startswith("A dated claim."), "a renewed leaf reads without any notice"
        error, text = tool("status", scope="local")
        assert stale_address not in text
        error, text = tool("find", terms="dated claim")
        assert "yellow" not in text and "green" not in text
        error, text = tool("info")
        assert not error and "Canonical procedure fixture." in text and "=== kt prove --local ===" in text
        error, text = tool("status", scope="local")
        assert "local:how/to/bake/the/fixture.md" not in text
        error, text = tool("find", terms="Whole new body", scope="global")
        assert not error and "local:" not in text
        error, text = tool("find", terms="Whole new body", root="local", limit=1)
        assert not error and "local:what/is/the/fixture.md" in text
        error, text = tool("find", terms="Whole new body", scope="local", root="global")
        assert error and "not both" in text
        error, text = tool("grep", pattern="Whole new body")
        assert not error and "local:what/is/the/fixture.md:" in text and "Whole new body." in text
        error, text = tool("grep", pattern="Whole new body", scope="global")
        assert not error and "no_matches" in text
        error, text = tool("grep", pattern="Whole new body", root="local")
        assert not error and "local:what/is/the/fixture.md:" in text
        error, text = tool("grep", pattern="Whole new body", scope="local", root="global")
        assert error and "not both" in text
        error, text = tool("grep", pattern=r"Whole \w+ body", regex=True, files_only=True)
        assert not error and text.strip() == "local:what/is/the/fixture.md"
        error, text = tool("grep", pattern="whole NEW body", ignore_case=True, context=1, limit=5)
        assert not error and "Whole new body." in text
        error, text = tool("grep", pattern="zzznope")
        assert not error and "no_matches" in text and "(exit 1)" in text
        error, text = tool("grep", pattern="-x-dash")
        assert not error and "no_matches" in text, "a leading dash is data, not an option"
        error, text = tool("grep", pattern="(", regex=True)
        assert error and "invalid regular expression" in text
        error, text = tool("grep", pattern="")
        assert error
        many = leaf.with_name("many.md")
        many.write_text("".join(f"pageMarker{i}\n" for i in range(502)))
        error, text = tool("grep", pattern="pageMarker", limit=500)
        assert not error and "next offset: 500" in text and "pageMarker500" not in text
        error, text = tool("grep", pattern="pageMarker", offset=500, context=1)
        assert not error and text.splitlines() == [
            f"local:what/is/the/many.md:{i+1}{'-' if i == 499 else ':'} pageMarker{i}"
            for i in (499, 500, 501)], text
        many.unlink()
        error, text = tool("grep", pattern="x", offset=-1)
        assert error and "offset" in text
        error, text = tool("grep", pattern="x", limit=0)
        assert error

        error, text = tool("read", address=address)
        assert not error and "status:" not in text and "Whole new body." in text

        external_edit("Line one.\nLine two.\nLine three.\n")
        error, text = tool("rewrite", address=address, revision=latest(), answer="Primary.\nLine two.\nThird.\n")
        assert not error, text
        assert "Primary.\nLine two.\nThird." in leaf.read_text()

        error, text = tool("undo", address=address, dry_run=True)
        assert not error and "+Line one." in text and "Primary." in leaf.read_text()
        error, text = tool("undo", address=address)
        assert not error and "Line one.\nLine two.\nLine three." in leaf.read_text() and "Primary." not in leaf.read_text()
        error, text = tool("rewrite", address=address, revision=latest(), answer="Line one.\nSecond.\nLine three.\n")
        assert not error
        error, text = tool("prove", scope="local", stamp=True)
        assert not error
        bad = project / ".knowledge" / "diagnostic.md"
        bad.write_text("Failure fixture.\n\nProof:\n\n```sh\necho MCP_CAUSE >&2\nexit 17\n```\n")
        error, text = tool("prove", scope="local", tokens=["diagnostic"], stamp=False)
        assert not error and "local:diagnostic.md line=" in text and "exit 17; stderr tail: MCP_CAUSE" in text
        bad.write_text("Silent fixture.\n\nProof:\n\n```sh\nexec >/dev/null 2>&1\nsleep 2\n```\n")
        error, text = tool("prove", scope="local", tokens=["diagnostic"], timeout=0.25)
        assert not error and "1 timed out" in text and "INCOMPLETE" in text, text
        bad.unlink()
        error, text = tool("undo", address=address)
        assert not error and "Line two." in leaf.read_text(), "a status stamp is not a change to the answer, so undo still works"
        error, text = tool("rewrite", address=address, revision=latest(), answer="Line one.\nSecond.\nLine three.\n")
        assert not error
        leaf.write_text(leaf.read_text() + "\nHand edit.\n")
        error, text = tool("undo", address=address)
        assert error and "changed after the recorded rewrite" in text and "Hand edit." in leaf.read_text(), "undo never clobbers later work"
        error, text = tool("undo", address="local:no/such/leaf.md")
        assert error

        result = rpc("tools/call", {"name": "find", "arguments": {"terms": "Line", "limit": 3}})["result"]
        assert not result["isError"] and result["structuredContent"]["exit"] in (0, 1)
        assert "matches=" in result["content"][0]["text"]
        found_items = result["structuredContent"]["results"]
        assert any(item["address"] == "local:what/is/the/fixture.md" and item["status"] in ("green", "yellow", "brown")
                   and isinstance(item["coverage"], int) for item in found_items), found_items
        plain = rpc("tools/call", {"name": "find", "arguments": {"terms": "Line"}})["result"]
        assert "structuredContent" in plain
        preview = project / ".knowledge/what/is/preview.md"
        preview.write_text("irrelevant introduction " * 100 + "Here is the LateNeedle.")
        for name, args in (("find", {"terms": "lateneedle"}), ("lookup", {"question": "lateneedle"})):
            result = rpc("tools/call", {"name": name, "arguments": args})["result"]
            excerpt = result["structuredContent"]["results"][0]["excerpt"]
            assert excerpt.endswith("Here is the LateNeedle.") and len(excerpt.encode()) <= 160, excerpt
            assert excerpt in result["content"][0]["text"]
        preview.unlink()
        # Continue past the MCP page-size ceiling, including tied scores.
        leaves = [project / f".knowledge/page{i:03}.md" for i in range(101)]
        for path in leaves:
            path.write_text("RankPagingMarker\n")
        args = {"terms": "RankPagingMarker", "scope": "local", "limit": 100}
        for name, query in (("find", {"terms": "RankPagingMarker"}),
                            ("lookup", {"question": "RankPagingMarker"}),
                            ("lookup", {"question": "where is RankPagingMarker"})):
            page = rpc("tools/call", {"name": name, "arguments": query})["result"]["structuredContent"]
            assert page["found"] >= page["adequate"] == 101 and page["truncated"] is True, page
            assert page["printed"] == len(page["results"]) == 3
        addresses = []
        for offset, count in [(0, 100), (100, 1), (101, 0)]:
            result = rpc("tools/call", {"name": "find", "arguments": {**args, "offset": offset}})["result"]
            page = result["structuredContent"]
            assert (page["offset"], page["found"], page["printed"]) == (offset, 101, count)
            assert page["truncated"] == (offset == 0)
            assert ("next offset: 100" in result["content"][0]["text"]) == (offset == 0)
            addresses.extend(item["address"] for item in page["results"])
        assert addresses == ["local:" + path.name for path in leaves]
        error, text = tool("find", **args, offset=-1)
        assert error and "offset" in text
        for path in leaves:
            path.unlink()

        error, text = tool("access_status")
        assert not error and "knowledgetrees.access_request" in text and str(vaults["vault"]) in text
        error, text = tool("access_status", root=str(vaults["vault"]))
        assert not error and "ask" in text and "knowledgetrees.access_request" in text
        error, text = tool("access_status", root=str(vaults["hidden"]))
        assert not error and "unavailable" in text
        error, text = tool("access_status", root="-x")
        assert error
        error, text = tool("access_status")
        assert "local tree" in text and "allowed everywhere" in text and "Give back access" in text, text
        error, text = tool("access_revoke", root="local")
        assert error and "local tree" in text
        error, text = tool("access_revoke", root=str(vaults["hidden"]))
        assert error and "unavailable" in text and "hidden" not in text
        error, text = tool("access_revoke", root="-x")
        assert error
        error, text = tool("access_revoke", root=str(vaults["vault"]), scope="galaxy")
        assert error
        error, text = tool("access_revoke", root=str(vaults["vault"]))
        assert not error and "nothing to revoke" in text, "an already-restricted root has nothing to revoke"
        error, text = tool("access_revoke", root=str(vaults["vault"]), scope="all")
        assert not error and "cannot show confirmation prompts" in text and "request_id kt-access-" in text
        error, text = tool("access_revoke", root="global")
        assert not error and "cannot show confirmation prompts" in text, "revoking the global root always needs the user"
        assert json.loads((root / "config.json").read_text())["roots"]["vault"]["access"] == "ask", "no change without the user"
        error, text = tool("access_status", root="relative/path")
        assert error

        # Without a client that can prompt, a request returns a one-time MCP continuation and grants nothing.
        error, text = tool("access_request", root=str(vaults["vault"]), reason="need the vault")
        assert not error and "knowledgetrees.access_confirm" in text and "cannot show approval prompts" in text
        assert "direct, unambiguous instruction" in text and "identity-owned access" in text
        pending_id = re.search(r"request_id: (kt-access-[A-Za-z0-9_-]+)", text).group(1)
        assert json.loads((root / "config.json").read_text())["projects"] == {}, "request alone never grants"
        error, text = tool("access_confirm", request_id="unknown", scope="project")
        assert error and "unknown" in text
        error, text = tool("access_confirm", request_id=pending_id, scope="project")
        assert not error and "explicit authorization" in text
        assert str(vaults["vault"].resolve()) in json.loads((root / "config.json").read_text())["projects"][str(project.resolve())]
        long_path = vaults["vault"] / "long.md"
        long_path.write_text("Initial text.\n")
        long_address = f"{vaults['vault'].resolve()}:long.md"
        for i in range(3):
            error, text = tool("read", address=long_address)
            assert not error, text
            digest = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
            marker = f"TrailingMarker{i}"
            error, text = tool("rewrite", address=long_address, revision=digest,
                               answer="α" * 4500 + " " + marker)
            assert not error, text
            error, text = tool("grep", pattern=marker)
            assert not error and marker in text and long_address in text, text
        long_path.unlink()
        error, text = tool("access_confirm", request_id=pending_id, scope="project")
        assert error and "already been used" in text
        error, text = tool("access_revoke", root=str(vaults["vault"]))
        assert not error
        error, text = tool("read", address=f"{vaults['vault'].resolve()}:how/to/read.md")
        assert error and "SECRET-vault" not in text, text
        error, text = tool("access_request", root=str(vaults["locked"]), reason="please")
        assert error and "denied" in text and "Do not work around" in text
        error, text = tool("access_request", root=str(vaults["hidden"]), reason="please")
        assert error and "unavailable" in text and "hidden" not in text
        error, text = tool("access_request", root="global", reason="already open")
        assert not error and "already readable" in text
        error, text = tool("access_request", root="-x", reason="x")
        assert error
        assert json.loads((root / "config.json").read_text()).get("projects", {}) == {}, "revocation removed the test grant"

        listed_prompts = {p["name"]: p for p in rpc("prompts/list")["result"]["prompts"]}
        assert set(listed_prompts) == {"frontier_review", "garden", "verify_leaf", "revoke_access"}
        got = rpc("prompts/get", {"name": "frontier_review"})["result"]["messages"][0]["content"]["text"]
        assert "Knowledge-tree frontier review" in got
        garden = rpc("prompts/get", {"name": "garden"})["result"]["messages"][0]["content"]["text"]
        assert "schedules" in garden and "do not infer poisoning" in garden
        got = rpc("prompts/get", {"name": "verify_leaf", "arguments": {"address": address}})["result"]["messages"][0]["content"]["text"]
        assert address in got and "knowledgetrees.grep" in got
        assert rpc("prompts/get", {"name": "verify_leaf"})["error"]["code"] == -32602
        assert rpc("prompts/get", {"name": "nope"})["error"]["code"] == -32602
        server.stdin.close()
        assert server.wait(timeout=10) == 0

        # A user-scoped Claude server may start outside the project. Its
        # project environment must select the local tree before any tool call.
        remote = subprocess.Popen([str(SERVER)], cwd=root,
                                  env={**env, "CLAUDE_PROJECT_DIR": str(project)}, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                   "params": {"name": "read", "arguments": {"address": address}}}
        remote.stdin.write(json.dumps(request) + "\n")
        remote.stdin.flush()
        response = json.loads(remote.stdout.readline())["result"]
        assert not response["isError"] and "Hand edit." in response["content"][0]["text"]
        remote.stdin.close()
        assert remote.wait(timeout=10) == 0

        # ---- elicitation: the user, not the model, answers approval prompts through the harness
        def start_client(capabilities, extra_env=None):
            client_env = {**env, **(extra_env or {})}
            if extra_env is None:
                for key in ("KT_SESSION_ID", "CODEX_THREAD_ID", "OPENCODE_SESSION_ID"):
                    client_env.pop(key, None)
            process = subprocess.Popen([str(SERVER)], cwd=project, env=client_env, text=True,
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

            def send(message):
                process.stdin.write(json.dumps(message) + "\n")
                process.stdin.flush()

            def receive():
                return json.loads(process.stdout.readline())
            send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": PROTOCOL, "capabilities": capabilities}})
            assert receive()["id"] == 1
            send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            return process, send, receive

        client, send, receive = start_client({"elicitation": {}})
        request_id = iter(range(100, 1000))

        def ask(root_path, reason="need it"):
            identifier = next(request_id)
            send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
                  "params": {"name": "access_request", "arguments": {"root": str(root_path), "reason": reason}}})
            return identifier

        def grants():
            return json.loads((root / "config.json").read_text())

        # Accept for this directory only.
        identifier = ask(vaults["vault"], "line1\nline2\x07" + "x" * 400)
        prompt = receive()
        assert prompt["method"] == "elicitation/create" and prompt["id"].startswith("kt-elicit-")
        assert str(vaults["vault"]) in prompt["params"]["message"] and str(project.resolve()) in prompt["params"]["message"]
        reason_line = next(line for line in prompt["params"]["message"].splitlines() if line.startswith("Reason (from the agent):"))
        assert "line1 line2 xxx" in reason_line and "\x07" not in prompt["params"]["message"] and len(reason_line) < 400
        schema = prompt["params"]["requestedSchema"]["properties"]["decision"]
        assert schema["enum"] == ["project", "project_and_subdirectories", "all"] and len(schema["enumNames"]) == 3
        assert "SECRET-vault" not in json.dumps(prompt), "the prompt never leaks the root's contents"
        send({"jsonrpc": "2.0", "id": "ping-1", "method": "ping"})
        assert receive() == {"jsonrpc": "2.0", "id": "ping-1", "result": {}}, "pings are answered mid-prompt"
        send({"jsonrpc": "2.0", "id": 99, "method": "tools/list"})  # arrives while the user is deciding
        assert grants()["projects"] == {}, "nothing is granted before the user answers"
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"decision": "project"}}})
        outcome = receive()
        assert outcome["id"] == identifier and not outcome["result"]["isError"] and "approved" in outcome["result"]["content"][0]["text"]
        deferred = receive()
        assert deferred["id"] == 99 and len(deferred["result"]["tools"]) == 23, "a request that arrived mid-prompt is still served"
        assert grants()["projects"][str(project.resolve())][str(vaults["vault"].resolve())] == "allow"
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "grep", "arguments": {"pattern": "SECRET-vault"}}})
        assert "SECRET-vault lives here." in receive()["result"]["content"][0]["text"], "the approved root is now searchable"
        identifier = ask(vaults["vault"])
        assert receive()["id"] == identifier, "an already-approved root needs no prompt"

        # Accept with subdirectories, and everywhere.
        identifier = ask(vaults["vault2"])
        prompt = receive()
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"decision": "project_and_subdirectories"}}})
        assert receive()["id"] == identifier
        assert grants()["projects"][str(project.resolve())][str(vaults["vault2"].resolve())] == {"access": "allow", "subdirectories": True}
        identifier = ask(vaults["vault3"])
        prompt = receive()
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"decision": "all"}}})
        assert receive()["id"] == identifier
        assert grants()["roots"]["vault3"]["access"] == "allow"

        # ---- revocation: narrowing this directory is direct; anything wider needs the user
        def call(name, **arguments):
            identifier = next(request_id)
            send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call", "params": {"name": name, "arguments": arguments}})
            return identifier

        def outcome(identifier):
            reply = receive()
            assert reply["id"] == identifier, reply
            return reply["result"]["isError"], reply["result"]["content"][0]["text"]
        here = str(project.resolve())
        identifier = call("access_status", root=str(vaults["vault"]))
        error, text = outcome(identifier)
        assert not error and "project grant" in text and "knowledgetrees.access_revoke" in text
        identifier = call("access_revoke", root=str(vaults["vault"]))
        error, text = outcome(identifier)  # no prompt was sent: the reply arrives directly
        assert not error and "requires approval again in this project" in text and "prompt the user" in text
        assert str(vaults["vault"].resolve()) not in grants()["projects"].get(here, {})
        identifier = call("grep", pattern="SECRET-vault lives")
        error, text = outcome(identifier)
        assert "no_matches" in text, "revoked access takes effect immediately"
        identifier = call("access_revoke", root=str(vaults["vault2"]))  # made "and subdirectories" for this directory
        error, text = outcome(identifier)
        assert not error and "requires approval again" in text
        assert str(vaults["vault2"].resolve()) not in grants()["projects"].get(here, {})
        identifier = call("access_revoke", root=str(vaults["vault3"]))  # allowed everywhere: overridden here only
        error, text = outcome(identifier)
        assert not error and grants()["projects"][here][str(vaults["vault3"].resolve())] == "ask"
        assert grants()["roots"]["vault3"]["access"] == "allow", "other projects are unaffected"
        for answer in ({"action": "decline"}, {"action": "accept", "content": {"confirm": False}}, {"action": "cancel"}):
            before = grants()
            identifier = call("access_revoke", root=str(vaults["vault3"]), scope="all")
            prompt = receive()
            assert prompt["method"] == "elicitation/create" and "Effect:" in prompt["params"]["message"]
            assert prompt["params"]["requestedSchema"]["properties"]["confirm"]["type"] == "boolean"
            send({"jsonrpc": "2.0", "id": prompt["id"], "result": answer})
            error, text = outcome(identifier)
            assert not error and "did not confirm" in text and grants() == before, "anything but a confirmed accept changes nothing"
        identifier = call("access_revoke", root=str(vaults["vault3"]), scope="all")
        prompt = receive()
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"confirm": True}}})
        error, text = outcome(identifier)
        assert not error and "in every project" in text
        assert grants()["roots"]["vault3"]["access"] == "ask" and here not in grants()["projects"]
        identifier = call("access_revoke", root="global")  # the global root needs the user even for one project
        prompt = receive()
        assert prompt["method"] == "elicitation/create"
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "decline"}})
        error, text = outcome(identifier)
        assert "did not confirm" in text and grants()["roots"]["global"]["access"] == "allow"

        # Denied and force-private roots never reach the user.
        for refused in ("locked", "hidden"):
            identifier = ask(vaults[refused])
            reply = receive()
            assert reply["id"] == identifier and reply["result"]["isError"], "no prompt may be sent for " + refused
        client.stdin.close()
        assert client.wait(timeout=10) == 0

        # Session-scoped access is offered when the harness supplies a stable session id and can be revoked directly.
        client, send, receive = start_client({"elicitation": {}}, {"KT_SESSION_ID": "fixture-session"})
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "access_request", "arguments": {
                  "root": str(base_extra), "reason": "temporary inspection", "preferred_scope": "session"}}})
        prompt = receive()
        session_schema = prompt["params"]["requestedSchema"]["properties"]["decision"]
        assert session_schema["enum"][0] == "session" and "project" in session_schema["enum"]
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"decision": "session"}}})
        assert not receive()["result"]["isError"]
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "access_revoke", "arguments": {"root": str(base_extra), "scope": "session"}}})
        reply = receive()
        assert not reply["result"]["isError"] and "temporary access" in reply["result"]["content"][0]["text"]
        client.stdin.close()
        assert client.wait(timeout=10) == 0

        # Decline, cancel, client errors, and invalid answers are reported without inventing a user refusal.
        for answer in ({"action": "decline"}, {"action": "cancel"}):
            client, send, receive = start_client({"elicitation": {}})
            before = grants()
            identifier = ask(base_extra)
            prompt = receive()
            send({"jsonrpc": "2.0", "id": prompt["id"], "result": answer})
            reply = receive()
            text = reply["result"]["content"][0]["text"]
            assert "MCP client" in text and "knowledgetrees.access_confirm" in text and "user declined" not in text.lower() and grants() == before
            identifier = ask(base_extra)
            prompt = receive()
            assert prompt["method"] == "elicitation/create", "an unshown client decline must not suppress a later request"
            send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "cancel"}})
            assert receive()["id"] == identifier
            client.stdin.close()
            assert client.wait(timeout=10) == 0
        client, send, receive = start_client({"elicitation": {}})
        before = grants()
        identifier = ask(base_extra)
        prompt = receive()
        send({"jsonrpc": "2.0", "id": prompt["id"], "error": {"code": -32603, "message": "prompt unavailable"}})
        reply = receive()
        text = reply["result"]["content"][0]["text"]
        assert "prompt unavailable" in text and "knowledgetrees.access_confirm" in text and grants() == before
        client.stdin.close()
        assert client.wait(timeout=10) == 0
        client, send, receive = start_client({"elicitation": {}})
        before = grants()
        identifier = ask(base_extra)
        prompt = receive()
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "accept", "content": {"decision": "everything"}}})
        reply = receive()
        invalid_text = reply["result"]["content"][0]["text"]
        assert not reply["result"]["isError"] and "invalid approval response" in invalid_text
        assert "knowledgetrees.access_confirm" in invalid_text and grants() == before
        client.stdin.close()
        assert client.wait(timeout=10) == 0

        # A client that advertises elicitation but never answers must not wedge the tool call.
        client, send, receive = start_client({"elicitation": {}}, {"KT_ELICITATION_TIMEOUT_SECONDS": "0.2"})
        before = grants()
        identifier = ask(base_extra)
        prompt = receive()
        assert prompt["method"] == "elicitation/create"
        reply = receive()
        assert reply["id"] == identifier and not reply["result"]["isError"]
        assert "did not answer" in reply["result"]["content"][0]["text"]
        assert "knowledgetrees.access_confirm" in reply["result"]["content"][0]["text"] and grants() == before
        # A late response after the timeout is ignored rather than answered as an unknown request.
        send({"jsonrpc": "2.0", "id": prompt["id"], "result": {"action": "cancel"}})
        send({"jsonrpc": "2.0", "id": 998, "method": "ping"})
        assert receive() == {"jsonrpc": "2.0", "id": 998, "result": {}}
        client.stdin.close()
        assert client.wait(timeout=10) == 0

        # A client without elicitation gets an MCP-native pending continuation instead of a shell command.
        client, send, receive = start_client({})
        identifier = ask(base_extra)
        reply = receive()
        fallback = reply["result"]["content"][0]["text"]
        assert reply["id"] == identifier and "knowledgetrees.access_confirm" in fallback and "kt access" not in fallback
        pending_id = re.search(r"request_id: (kt-access-[A-Za-z0-9_-]+)", fallback).group(1)
        assert reply["result"]["structuredContent"]["pending"]["request_id"] == pending_id
        assert reply["result"]["structuredContent"]["changed"] is False
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "access_confirm", "arguments": {"request_id": pending_id, "scope": "project"}}})
        reply = receive()
        assert reply["id"] == identifier and not reply["result"]["isError"]
        assert grants()["projects"][str(project.resolve())][str(base_extra.resolve())] == "allow"
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "access_revoke", "arguments": {"root": str(base_extra), "scope": "all"}}})
        reply = receive()
        revoke_fallback = reply["result"]["content"][0]["text"]
        revoke_id = re.search(r"request_id (kt-access-[A-Za-z0-9_-]+)", revoke_fallback).group(1)
        assert "cannot show confirmation prompts" in revoke_fallback and grants()["roots"]["extra"]["access"] == "ask"
        identifier = next(request_id)
        send({"jsonrpc": "2.0", "id": identifier, "method": "tools/call",
              "params": {"name": "access_revoke", "arguments": {
                  "root": str(base_extra), "scope": "all", "request_id": revoke_id}}})
        reply = receive()
        assert not reply["result"]["isError"] and "explicit authorization" in reply["result"]["content"][0]["text"]
        assert str(base_extra.resolve()) not in grants()["projects"].get(str(project.resolve()), {})
        client.stdin.close()
        assert client.wait(timeout=10) == 0

        # Initialization returns structured root details alongside its text acknowledgement.
        init_project = root / "init-project"
        init_project.mkdir()
        init_server = subprocess.Popen([str(SERVER)], cwd=init_project, env=env, text=True,
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE)

        def init_rpc(identifier, method, params):
            init_server.stdin.write(json.dumps(
                {"jsonrpc": "2.0", "id": identifier, "method": method, "params": params}) + "\n")
            init_server.stdin.flush()
            return json.loads(init_server.stdout.readline())

        assert init_rpc(1, "initialize", {"protocolVersion": PROTOCOL, "capabilities": {}})["id"] == 1
        init_server.stdin.write(json.dumps(
            {"jsonrpc": "2.0", "method": "notifications/initialized"}) + "\n")
        init_server.stdin.flush()
        init_reply = init_rpc(2, "tools/call", {
            "name": "init", "arguments": {"project": True, "orientation": "MCP initialized.\n"}})["result"]
        assert not init_reply["isError"] and init_reply["content"][0]["text"] == "Initialized."
        init_structured = init_reply["structuredContent"]
        init_root = init_project / ".knowledge"
        assert init_structured["label"] == "local"
        assert init_structured["path"] == str(init_root.resolve())
        assert init_structured["policy"] == "ask" and init_structured["project"] is True
        assert init_structured["branches"] == ["how", "what", "where", "why", "does", "is"]
        assert init_structured["orientation"] == str((init_root / "where/am/i.md").resolve())
        assert (init_root / "where/am/i.md").read_text() == "MCP initialized.\n"
        assert (init_root / "what/is/the/spec.md").read_bytes() == b""
        assert (init_root / "what/is/the/plan.md").read_bytes() == b""
        assert json.loads((root / "config.json").read_text())["roots"][init_structured["name"]] == {
            "path": str(init_root.resolve()), "access": "ask"}
        init_server.stdin.close()
        assert init_server.wait(timeout=10) == 0
    print("mcp server checks passed")


def test_rewrite_receipt_race():
    """A concurrent write between read and rewrite must force a reread, and a
    rejected rewrite must not become the session's receipt or undo baseline."""
    with tempfile.TemporaryDirectory(prefix="kt mcp receipt ") as temporary:
        root = Path(temporary)
        global_root = root / "global"
        global_root.mkdir()
        project = root / "project"
        (project / ".knowledge").mkdir(parents=True)
        (root / "config.json").write_text(json.dumps({"roots": {
            "global": {"path": str(global_root), "access": "allow"}}}))
        env = {**os.environ, "KT_GLOBAL_ROOT": str(global_root), "KT_CONFIG": str(root / "config.json"),
               "KT_MCP_CLI": str(KT), "KT_REWRITE_STATE_DIR": str(root / "rewrite-state")}
        leaf = project / ".knowledge/test.md"
        leaf.write_text("---\nstatus: green\n---\n\nBefore.\n")
        server = subprocess.Popen([str(SERVER)], cwd=project, env=env, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE)
        counter = iter(range(1, 100))

        def rpc(method, params=None, notify=False):
            message = {"jsonrpc": "2.0", "method": method,
                       **({"params": params} if params is not None else {})}
            if not notify:
                message["id"] = next(counter)
            server.stdin.write(json.dumps(message) + "\n")
            server.stdin.flush()
            return None if notify else json.loads(server.stdout.readline())

        def tool(tool_name, **arguments):
            result = rpc("tools/call", {"name": tool_name, "arguments": arguments})["result"]
            return result["isError"], result["content"][0]["text"]

        rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}})
        rpc("notifications/initialized", notify=True)
        error, text = tool("read", address="local:test.md")
        assert not error, text
        revision = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        # Another writer commits after the read and before the rewrite lands.
        leaf.write_text("---\nstatus: green\n---\n\nConcurrent writer.\n")
        error, text = tool("rewrite", address="local:test.md", revision=revision,
                           answer="  Supplied answer.\n")
        assert error and ("stale" in text or "changed" in text), text
        assert "Concurrent writer." in leaf.read_text(), "a concurrent edit must not be clobbered"
        # The rejected rewrite records neither undo history nor a fresh receipt.
        error, text = tool("undo", address="local:test.md")
        assert error and "nothing to undo" in text, text
        error, text = tool("renew", address="local:test.md")
        assert error and "changed since you read it" in text, text
        # Rereading and committing makes the written answer the session baseline.
        error, text = tool("read", address="local:test.md")
        assert not error, text
        revision = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        error, text = tool("rewrite", address="local:test.md", revision=revision,
                           answer="  Supplied answer.\n")
        assert not error and "+  Supplied answer." in text, text
        committed = re.search(r"^Revision: ([a-f0-9]{64})$", text, re.M).group(1)
        assert committed == hashlib.sha256(leaf.read_bytes()).hexdigest()
        assert "Supplied answer." in leaf.read_text() and "Concurrent writer" not in leaf.read_text()
        error, text = tool("undo", address="local:test.md")
        assert not error and "Concurrent writer." in leaf.read_text() and "Supplied answer." not in leaf.read_text()
        server.stdin.close()
        assert server.wait(timeout=10) == 0


if __name__ == "__main__":
    test_rewrite_receipt_race()
    main()
