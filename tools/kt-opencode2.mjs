// OpenCode 2 plugin API: the shared handler owns kt info rendering and maintenance turns.
import { spawn } from "node:child_process";
import { homedir } from "node:os";
import { join } from "node:path";

export default {
  id: "knowledgetrees",
  async setup(ctx) {
    const turns = new Map();
    const handler = join(process.env.KT_GLOBAL_ROOT || join(homedir(), ".knowledge"), ".tools", "kt-hooks");
    const run = (event, payload) => new Promise(resolve => {
      const python = process.env.KT_HOOK_PYTHON;
      const child = python
        ? spawn(python, [handler, "opencode", event], {
            cwd: ctx.location.directory, stdio: ["pipe", "pipe", "pipe"] })
        : spawn(handler, ["opencode", event], {
            cwd: ctx.location.directory, stdio: ["pipe", "pipe", "pipe"] });
      let output = "";
      const timer = setTimeout(() => { child.kill(); resolve({}); }, 5000);
      child.stdout.on("data", chunk => { output += chunk; });
      child.stderr.on("data", chunk => { console.error(String(chunk).trim()); });
      child.on("error", error => { clearTimeout(timer); console.error("kt-hooks:", error.message); resolve({}); });
      child.on("close", () => { clearTimeout(timer); try { resolve(JSON.parse(output)); } catch { resolve({}); } });
      child.stdin.on("error", () => {});
      child.stdin.end(JSON.stringify(payload));
    });
    // Keep one startup block in per-request context, not a repeated conversation message.
    const startup = await run("start", { source: "startup", cwd: ctx.location.directory });
    const inject = event => {
      if (startup.additionalContext && !event.system.some(part => part.text?.includes("Knowledge-tree startup:")))
        event.system.push({ type: "text", text: startup.additionalContext });
    };
    await ctx.session.hook("context", inject);
    await ctx.session.hook("compaction", event => {
      inject(event);
      event.system.push({ type: "text", text: "Preserve knowledge-tree initialization, checked roots/evidence and unresolved gaps. After compaction restore missing context without repeating completed startup checks." });
    });
    await ctx.session.hook("prompt", event => { turns.set(event.sessionID, []); });
    await ctx.tool.hook("execute.after", event => {
      if (!turns.has(event.sessionID)) turns.set(event.sessionID, []);
      turns.get(event.sessionID).push({ name: event.tool, input: event.input });
    });
    await ctx.session.hook("experimental.idle", async event => {
      const reminder = await run("stop", { sessionID: event.sessionID, tools: turns.get(event.sessionID) || [] });
      if (reminder.decision === "block") await ctx.session.synthetic({
        sessionID: event.sessionID, text: reminder.reason, description: "Knowledge-tree maintenance", resume: true });
    });
  }
};
