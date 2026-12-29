// NexIOS pre-LLM context economy plugin (OpenCode V2 server plugin).
//
// Registered only in NexIOS project / rendered agent configs and gated at
// runtime to NexIOS checkouts. Before each model call (session.hook("context")),
// old large tool-result text in the outgoing request is replaced by a compact
// marker pointing at a content-addressed densely sidecar. Persisted history is
// untouched; the current prompt and recent messages are never compressed.
// All replacement savings are logged to the shared context metrics ledger by
// tools/context_auto_worker.py (tool=auto_context_hook): original_tokens is
// compared against the compact marker's token count (what the model actually
// receives), not the dense payload stored in the sidecar.

import { spawn } from "node:child_process";
import { existsSync } from "node:fs";
import { fileURLToPath } from "node:url";
import path from "node:path";
import readline from "node:readline";

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, "..", "..");
const PYTHON =
  process.env.NEXIOS_CONTEXT_PYTHON ||
  path.join(REPO_ROOT, ".venv", "bin", "python");
const WORKER = path.join(REPO_ROOT, "tools", "context_auto_worker.py");
const MARKER_PREFIX = "[DENSELY-AUTO-COMPRESSED";
const MIN_CHARS = Number(process.env.NEXIOS_CONTEXT_AUTO_MIN_CHARS || "6000");
const KEEP_RECENT = Number(process.env.NEXIOS_CONTEXT_KEEP_RECENT || "6");
const WORKER_TIMEOUT_MS = Number(
  process.env.NEXIOS_CONTEXT_AUTO_TIMEOUT_MS || "15000"
);

export function isNexiosProject(directory) {
  if (!directory || typeof directory !== "string") return false;
  return (
    existsSync(path.join(directory, "prompts", "CODING_STYLE.md")) &&
    existsSync(path.join(directory, "src", "kernel"))
  );
}

function shouldSkipToolName(name) {
  if (!name) return false;
  return (
    name.includes("densely_") ||
    name.includes("supercompress_") ||
    name.startsWith("context_") ||
    name === "context"
  );
}

class DenseWorker {
  constructor() {
    this.proc = null;
    this.reader = null;
    this.pending = new Map();
    this.nextId = 1;
    this.disposed = false;
  }

  start() {
    if (this.proc || this.disposed) return;
    this.proc = spawn(PYTHON, [WORKER], {
      stdio: ["pipe", "pipe", "ignore"],
      env: { ...process.env, PYTHONUNBUFFERED: "1" },
    });
    this.proc.on("error", (err) => this._failAll(err));
    this.proc.on("exit", () => {
      this._failAll(new Error("context worker exited"));
      this.proc = null;
    });
    this.reader = readline.createInterface({ input: this.proc.stdout });
    this.reader.on("line", (line) => {
      let message;
      try {
        message = JSON.parse(line);
      } catch {
        return;
      }
      const id = message && message.id;
      const entry = this.pending.get(id);
      if (!entry) return;
      this.pending.delete(id);
      clearTimeout(entry.timer);
      entry.resolve(message);
    });
  }

  _failAll(error) {
    for (const [id, entry] of this.pending) {
      clearTimeout(entry.timer);
      entry.reject(error);
      this.pending.delete(id);
    }
  }

  compress(text, meta = {}) {
    if (this.disposed) return Promise.resolve(null);
    try {
      this.start();
    } catch {
      return Promise.resolve(null);
    }
    if (!this.proc || !this.proc.stdin || this.proc.stdin.destroyed) {
      return Promise.resolve(null);
    }
    const id = `${process.pid}-${this.nextId++}`;
    return new Promise((resolve) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        resolve(null);
      }, WORKER_TIMEOUT_MS);
      this.pending.set(id, {
        resolve,
        reject: () => resolve(null),
        timer,
      });
      try {
        this.proc.stdin.write(
          JSON.stringify({
            op: "compress",
            id,
            text,
            session: String(meta.sessionID || ""),
            agent: meta.agent || "",
            tool: meta.tool || "",
            message_id: meta.messageID || "",
          }) + "\n"
        );
      } catch {
        clearTimeout(timer);
        this.pending.delete(id);
        resolve(null);
      }
    });
  }

  dispose() {
    this.disposed = true;
    this._failAll(new Error("plugin disposed"));
    try {
      this.reader?.close?.();
    } catch {}
    try {
      this.proc?.kill?.();
    } catch {}
    this.proc = null;
  }
}

async function maybeCompressText(text, meta, compress) {
  if (typeof text !== "string") return null;
  if (text.length < MIN_CHARS) return null;
  if (text.startsWith(MARKER_PREFIX)) return null;
  const response = await compress(text, meta);
  if (
    response &&
    response.ok === true &&
    response.compressible === true &&
    typeof response.marker === "string"
  ) {
    return response;
  }
  return null;
}

async function compressResultPart(part, meta, compress, stats) {
  const result = part?.result;
  if (!result || typeof result !== "object") return;
  const toolName = part.name || part.tool || "tool";
  if (shouldSkipToolName(toolName)) return;
  if (result.type === "text" && typeof result.value === "string") {
    const response = await maybeCompressText(
      result.value,
      { ...meta, tool: toolName },
      compress
    );
    if (response) {
      result.value = response.marker;
      stats.replaced += 1;
      stats.saved_tokens += Number(response.saved_tokens || 0);
    }
    return;
  }
  if (result.type === "content" && Array.isArray(result.value)) {
    for (const item of result.value) {
      if (!item || item.type !== "text" || typeof item.text !== "string") continue;
      const response = await maybeCompressText(
        item.text,
        { ...meta, tool: toolName },
        compress
      );
      if (response) {
        item.text = response.marker;
        stats.replaced += 1;
        stats.saved_tokens += Number(response.saved_tokens || 0);
      }
    }
  }
}

export async function compressRequestMessages(event, compress, options = {}) {
  const stats = { replaced: 0, saved_tokens: 0 };
  const messages = event?.messages;
  if (!Array.isArray(messages) || messages.length === 0) return stats;
  const keepRecent = options.keepRecent ?? KEEP_RECENT;
  const cutoff = Math.max(0, messages.length - keepRecent);
  if (cutoff <= 0) return stats;
  for (let i = 0; i < cutoff; i += 1) {
    const message = messages[i];
    if (!message || typeof message !== "object") continue;
    if (message.role !== "tool") continue;
    const parts = Array.isArray(message.content) ? message.content : [];
    for (const part of parts) {
      if (!part || typeof part !== "object" || part.type !== "tool-result") {
        continue;
      }
      const meta = {
        sessionID: event.sessionID,
        agent: event.agent,
        messageID: message.id || `idx-${i}`,
      };
      await compressResultPart(part, meta, compress, stats);
    }
  }
  return stats;
}

export default {
  id: "nexios-context-economy",
  async setup(ctx) {
    const directory = ctx?.location?.directory || process.cwd();
    if (!isNexiosProject(directory)) return;
    if (typeof ctx?.session?.hook !== "function") return;
    const worker = new DenseWorker();
    const registrations = [];
    try {
      const registration = await ctx.session.hook("context", async (event) => {
        try {
          await compressRequestMessages(event, (text, meta) =>
            worker.compress(text, meta)
          );
        } catch {
          // Compression must never break a model request.
        }
      });
      if (registration) registrations.push(registration);
    } catch {
      worker.dispose();
      return;
    }
    return async () => {
      for (const registration of registrations) {
        try {
          await registration?.dispose?.();
        } catch {}
      }
      worker.dispose();
    };
  },
};
