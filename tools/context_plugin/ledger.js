// Shared ledger aggregation helpers for the NexIOS context TUI sidebar.
import { readFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";

export function defaultLedgerPath() {
  if (process.env.NEXIOS_CONTEXT_LEDGER) return process.env.NEXIOS_CONTEXT_LEDGER;
  return path.join(
    os.homedir(),
    ".local",
    "state",
    "nexios",
    "context-metrics.jsonl"
  );
}

function emptyTotals() {
  return {
    events: 0,
    original_tokens: 0,
    output_tokens: 0,
    saved_tokens: 0,
    restored_tokens: 0,
    net_saved_tokens: 0,
    savings_pct: 0,
  };
}

function addRecord(totals, record) {
  totals.events += 1;
  const kind = record.kind;
  if (kind === "compress" || kind === "trim") {
    const original = Number(record.original_tokens || 0);
    const output = Number(record.output_tokens || 0);
    const saved =
      record.saved_tokens !== undefined && record.saved_tokens !== null
        ? Number(record.saved_tokens)
        : original - output;
    totals.original_tokens += original;
    totals.output_tokens += output;
    totals.saved_tokens += saved;
  } else if (kind === "expand" || kind === "search") {
    totals.restored_tokens += Number(record.returned_tokens || 0);
  }
}

function finishTotals(totals) {
  totals.net_saved_tokens = totals.saved_tokens - totals.restored_tokens;
  totals.savings_pct = totals.original_tokens
    ? Math.round((1000 * totals.saved_tokens) / totals.original_tokens) / 10
    : 0;
  return totals;
}

export function summarizeLedgerFile(file = defaultLedgerPath()) {
  const total = emptyTotals();
  const sessions = {};
  let text;
  try {
    text = readFileSync(file, "utf8");
  } catch {
    return { ...finishTotals(total), sessions };
  }
  for (const line of text.split(/\r?\n/)) {
    if (!line.trim()) continue;
    let record;
    try {
      record = JSON.parse(line);
    } catch {
      continue;
    }
    if (!record || typeof record !== "object") continue;
    addRecord(total, record);
    const sessionID = record.session;
    if (typeof sessionID === "string" && sessionID) {
      if (!sessions[sessionID]) sessions[sessionID] = emptyTotals();
      addRecord(sessions[sessionID], record);
    }
  }
  finishTotals(total);
  for (const key of Object.keys(sessions)) finishTotals(sessions[key]);
  return { ...total, sessions };
}

export function formatCompactTokens(value) {
  const number = Number(value || 0);
  const abs = Math.abs(number);
  if (abs >= 1_000_000) return `${(number / 1_000_000).toFixed(2)}M`;
  if (abs >= 1_000) return `${(number / 1_000).toFixed(1)}k`;
  return String(Math.round(number));
}
