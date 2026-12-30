// NexIOS context-savings sidebar panel for the OpenCode TUI.
// Polls the shared context-metrics ledger and shows session/all-time savings.
import { existsSync } from "node:fs";
import path from "node:path";
import { createSignal } from "solid-js";
import { Plugin } from "@opencode/plugin/tui";
import {
  defaultLedgerPath,
  formatCompactTokens,
  summarizeLedgerFile,
} from "./ledger.js";

function isNexiosProject(directory: string | undefined): boolean {
  if (!directory) return false;
  return (
    existsSync(path.join(directory, "prompts", "CODING_STYLE.md")) &&
    existsSync(path.join(directory, "src", "kernel"))
  );
}

export default Plugin.define({
  id: "nexios-context-economy-tui",
  setup(context) {
    const directory = context.location?.directory || process.cwd();
    if (!isNexiosProject(directory)) return;
    const ledger = defaultLedgerPath();
    const [summary, setSummary] = createSignal(summarizeLedgerFile(ledger));
    const timer = setInterval(() => {
      try {
        setSummary(summarizeLedgerFile(ledger));
      } catch {
        // Keep the last good snapshot.
      }
    }, 1500);
    if (typeof timer.unref === "function") timer.unref();

    const disposeSlot = context.ui.slot({
      append: "sidebar.content",
      render: ({ sessionID }) => {
        const current = summary();
        const session = current.sessions?.[sessionID];
        const baseColor = context.theme.text.base;
        const saved = session
          ? `${formatCompactTokens(session.net_saved_tokens)} (${session.savings_pct.toFixed(1)}%) · ${session.events} ops`
          : "no savings yet";
        const total = `${formatCompactTokens(current.net_saved_tokens)} (${current.savings_pct.toFixed(1)}%) · ${current.events} ops`;
        return (
          <box flexDirection="column">
            <text fg={baseColor}>CONTEXT SAVINGS</text>
            <text fg={baseColor}>{`session: ${saved}`}</text>
            <text fg={baseColor}>{`all: ${total}`}</text>
          </box>
        );
      },
    });

    return () => {
      clearInterval(timer);
      disposeSlot();
    };
  },
});
