// Node validation for the NexIOS pre-LLM context plugin (no OpenCode needed).
// Run: node tools/test_context_plugin.mjs
import assert from "node:assert/strict";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import plugin, {
  compressRequestMessages,
  isNexiosProject,
} from "./context_plugin/index.js";
import {
  formatCompactTokens,
  summarizeLedgerFile,
} from "./context_plugin/ledger.js";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

assert.equal(isNexiosProject(ROOT), true, "repo root is a NexIOS checkout");
assert.equal(isNexiosProject("/tmp"), false, "non-NexIOS dir is gated out");

const oldLarge = "old log line\n".repeat(600);
const recentLarge = "recent log line\n".repeat(600);
const messages = [
  { role: "user", id: "u1", content: [{ type: "text", text: oldLarge }] },
  {
    role: "tool",
    id: "t1",
    content: [
      {
        type: "tool-result",
        id: "call1",
        name: "bash",
        result: { type: "text", value: oldLarge },
      },
    ],
  },
  {
    role: "tool",
    id: "t2",
    content: [
      {
        type: "tool-result",
        id: "call2",
        name: "densely_compress_file",
        result: { type: "text", value: oldLarge },
      },
    ],
  },
  {
    role: "tool",
    id: "t3",
    content: [
      {
        type: "tool-result",
        id: "call3",
        name: "grep",
        result: {
          type: "content",
          value: [{ type: "text", text: oldLarge }],
        },
      },
    ],
  },
];
for (let i = 0; i < 6; i += 1) {
  messages.push({
    role: "tool",
    id: `recent-${i}`,
    content: [
      {
        type: "tool-result",
        id: `r${i}`,
        name: "bash",
        result: { type: "text", value: recentLarge },
      },
    ],
  });
}

let calls = 0;
const stats = await compressRequestMessages(
  { messages, sessionID: "ses_test", agent: "dev" },
  async (text, meta) => {
    calls += 1;
    assert.equal(meta.agent, "dev");
    return {
      ok: true,
      compressible: true,
      marker: `[DENSELY-AUTO-COMPRESSED ${meta.tool} ${text.length}]`,
      saved_tokens: 1000,
    };
  },
  { keepRecent: 6 }
);

// Only t1 (old enough, non-context tool, text result) and t3 (content result)
// are compressed; user text, context-tool output, and recent tool results are
// untouched.
assert.equal(calls, 2, "only eligible old tool results compressed");
assert.equal(stats.replaced, 2);
assert.equal(stats.saved_tokens, 2000);
assert.equal(messages[0].content[0].text, oldLarge, "user prompt untouched");
assert.equal(
  messages[1].content[0].result.value,
  `[DENSELY-AUTO-COMPRESSED bash ${oldLarge.length}]`
);
assert.equal(
  messages[2].content[0].result.value,
  oldLarge,
  "context MCP tool output untouched"
);
assert.equal(
  messages[3].content[0].result.value[0].text,
  `[DENSELY-AUTO-COMPRESSED grep ${oldLarge.length}]`
);
for (let i = 0; i < 6; i += 1) {
  assert.equal(
    messages[4 + i].content[0].result.value,
    recentLarge,
    "recent messages remain exact"
  );
}

console.log("context plugin pure tests passed: 2 replacements, 2000 tokens saved");

// End-to-end plugin setup -> context hook -> persistent Python worker -> ledger.
const tmp = mkdtempSync(path.join(os.tmpdir(), "nexios-context-plugin-test-"));
process.env.NEXIOS_CONTEXT_DIR = path.join(tmp, "cache");
process.env.NEXIOS_CONTEXT_LEDGER = path.join(tmp, "metrics.jsonl");
process.env.NEXIOS_CONTEXT_AUTO_MIN_TOKENS = "100";
process.env.NEXIOS_CONTEXT_AUTO_MIN_SAVED = "20";

let registered;
const fakeCtx = {
  location: { directory: ROOT },
  session: {
    async hook(name, callback) {
      registered = { name, callback };
      return { async dispose() {} };
    },
  },
};
const cleanup = await plugin.setup(fakeCtx);
assert.equal(registered?.name, "context", "context hook registered");
assert.equal(typeof cleanup, "function", "cleanup returned");

const event = {
  sessionID: "ses_plugin_test",
  agent: "dev",
  messages: [
    {
      role: "tool",
      id: "m1",
      content: [
        {
          type: "tool-result",
          id: "call1",
          name: "bash",
          result: { type: "text", value: oldLarge },
        },
      ],
    },
    ...Array.from({ length: 6 }, (_, i) => ({
      role: "tool",
      id: `recent-${i}`,
      content: [
        {
          type: "tool-result",
          id: `r${i}`,
          name: "bash",
          result: { type: "text", value: recentLarge },
        },
      ],
    })),
  ],
};
await registered.callback(event);
const replaced = event.messages[0].content[0].result.value;
assert.match(replaced, /^\[DENSELY-AUTO-COMPRESSED /, "marker written");
assert.match(replaced, /sidecar=/, "sidecar path included");
assert.equal(
  event.messages[1].content[0].result.value,
  recentLarge,
  "recent message untouched by hook"
);
const ledgerLines = readFileSync(process.env.NEXIOS_CONTEXT_LEDGER, "utf8")
  .trim()
  .split("\n");
assert.equal(ledgerLines.length, 1, "one ledger event recorded");
const record = JSON.parse(ledgerLines[0]);
assert.equal(record.kind, "compress");
assert.equal(record.tool, "auto_context_hook");
assert.equal(record.agent, "dev");
assert.ok(record.saved_tokens > 0, "saved tokens logged");
assert.ok(record.saved_tokens > record.payload_tokens, "marker savings exceed payload token count");
assert.ok(
  record.saved_tokens === record.original_tokens - record.output_tokens,
  "saved = original - marker output tokens"
);
assert.ok(record.artifact.endsWith(".dense"), "sidecar artifact recorded");

// Non-NexIOS project must not register any hook.
const otherCleanup = await plugin.setup({
  location: { directory: tmp },
  session: { async hook() { throw new Error("must not register outside NexIOS"); } },
});
assert.equal(otherCleanup, undefined, "gated out outside NexIOS");

await cleanup();
rmSync(tmp, { recursive: true, force: true });
console.log("context plugin end-to-end hook tests passed");

// TUI sidebar ledger aggregation + compact formatting.
const ledgerTmp = mkdtempSync(path.join(os.tmpdir(), "nexios-ledger-test-"));
const ledgerFile = path.join(ledgerTmp, "metrics.jsonl");
writeFileSync(
  ledgerFile,
  [
    JSON.stringify({
      kind: "compress",
      original_tokens: 1000,
      output_tokens: 100,
      saved_tokens: 900,
      session: "s1",
    }),
    JSON.stringify({ kind: "expand", returned_tokens: 50, session: "s1" }),
    JSON.stringify({
      kind: "compress",
      original_tokens: 500,
      output_tokens: 50,
      saved_tokens: 450,
      session: "s2",
    }),
  ].join("\n")
);
const sidebar = summarizeLedgerFile(ledgerFile);
assert.equal(sidebar.events, 3);
assert.equal(sidebar.saved_tokens, 1350);
assert.equal(sidebar.restored_tokens, 50);
assert.equal(sidebar.net_saved_tokens, 1300);
assert.equal(sidebar.savings_pct, 90);
assert.equal(sidebar.sessions.s1.net_saved_tokens, 850);
assert.equal(sidebar.sessions.s2.net_saved_tokens, 450);
assert.equal(formatCompactTokens(644435), "644.4k");
assert.equal(formatCompactTokens(1234567), "1.23M");
rmSync(ledgerTmp, { recursive: true, force: true });
console.log("context TUI ledger/sidebar tests passed");
