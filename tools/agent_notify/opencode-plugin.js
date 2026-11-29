// opencode plugin: forwards permission requests and session idle to the e-paper board.
// Install: copy to ~/.config/opencode/plugins/ (global) or .opencode/plugins/ (project).
// Uses the v1 plugin shape ({ $, directory } => hooks). Event names differ between
// opencode releases, so several aliases are handled; run with AGENT_NOTIFY_DEBUG=1
// to log event types and adjust.
const SCRIPT = process.env.AGENT_NOTIFY_SCRIPT || `${process.env.HOME}/bin/agent_notify.py`

export const AgentNotify = async ({ $, directory }) => {
  const proj = (directory || process.cwd()).split(/[\\/]/).filter(Boolean).pop() || ""
  const run = async (args) => {
    try {
      await $`python3 ${SCRIPT} ${args}`.quiet().nothrow()
    } catch {}
  }
  return {
    event: async ({ event }) => {
      const t = event?.type || ""
      const p = event?.properties || {}
      if (process.env.AGENT_NOTIFY_DEBUG) console.error("[agent_notify]", t)
      if (t === "permission.updated" || t === "permission.asked") {
        const title = p.type || p.permission || p.tool || "Permission"
        const msg = p.title || p.message || (Array.isArray(p.patterns) ? p.patterns.join(" ") : p.pattern) || ""
        const id = String(p.id || p.requestID || "").slice(0, 16)
        const args = ["notify", "--agent", "opencode", "--kind", "permission",
          "--title", String(title), "--msg", String(msg), "--proj", proj]
        if (id) args.push("--id", id)
        await run(args)
      } else if (t === "permission.replied") {
        await run(["clear"])
      } else if (t === "session.idle") {
        await run(["notify", "--agent", "opencode", "--kind", "idle", "--msg", "Finished", "--proj", proj])
      }
    },
  }
}
