import { spawn } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import pg from "pg";
import { startFakeLlm, type Step } from "./fake_llm.ts";

const HERE = import.meta.dirname;
const REPO = resolve(HERE, "../..");

type T = { after(fn: () => unknown): void };

/**
 * 一个临时的 schema，用完删掉。里面有个自己的 now()：真时间加上 clock 表里的偏移。
 * search_path 把它排在系统函数前面，所以 schema.sql 建表时用的就是它，改一下偏移就能「到第二天」，被测代码不用改。
 */
export async function database(t: T) {
  const base = process.env.QUANT_DATABASE_URL;
  if (!base) throw new Error("harness 的测试要用 Postgres：先设置 QUANT_DATABASE_URL");
  const schema = `test_${Math.random().toString(16).slice(2, 14)}`;
  const url = `${base}${base.includes("?") ? "&" : "?"}options=-c%20search_path%3D${schema},pg_catalog`;
  const admin = new pg.Client({ connectionString: base });
  await admin.connect();
  t.after(async () => { await admin.query(`drop schema if exists ${schema} cascade`); await admin.end(); });
  await admin.query(`create schema ${schema}`);
  await admin.query(`set search_path to ${schema}, pg_catalog`);
  await admin.query(`create table clock (shift interval not null); insert into clock values ('0');
    create function now() returns timestamptz language sql stable as $$ select pg_catalog.now() + shift from ${schema}.clock $$`);
  await admin.query(readFileSync(join(REPO, "research/ledger/schema.sql"), "utf8"));
  await admin.query("update llm_budget set daily_usd = 1000"); // 默认的 10 美元会混进不测每日预算的用例
  return {
    url, admin, schema,
    daily: (usd: string) => admin.query("update llm_budget set daily_usd = $1", [usd]),
    shift: (interval: string) => admin.query("update clock set shift = $1", [interval]),
    /** 账本里 harness 记了几条、一共多少。 */
    spent: async () => (await admin.query("select count(*)::int as n, coalesce(sum(cost_usd), 0)::text as usd from llm_usage where source = 'harness'")).rows[0],
  };
}

/** 一套隔离的环境：临时目录、临时 schema、假模型、假 MCP 服务。cli() 起真的命令行子进程。 */
export async function sandbox(t: T, script: Step[], extraEnv: Record<string, string> = {},
  { model = {}, ...fake }: { model?: Record<string, unknown> } & Parameters<typeof startFakeLlm>[2] = {}) {
  const db = await database(t);
  const dir = mkdtempSync(join(tmpdir(), "agent-test-"));
  const llm = await startFakeLlm(script, join(dir, "llm.log"), fake);
  t.after(() => llm.close()); // 断言失败时也要关掉，否则测试进程退不出来
  // 单价按每百万 token 计：10 万输入 + 1000 输出 = 0.5 + 0.025 = 0.525 美元一次请求
  writeFileSync(join(dir, "model.json"), JSON.stringify({
    provider: "fake", id: "fake", apiKeyEnv: "FAKE_KEY",
    cost: { input: 5, output: 25, cacheRead: 0, cacheWrite: 0 }, contextWindow: 1_000_000, maxTokens: 8000,
    ...model, baseUrl: model.api === "anthropic-messages" ? llm.url : `${llm.url}/v1`,
  }));
  const env = {
    ...process.env, NODE_NO_WARNINGS: "1", FAKE_MCP_DIR: dir, FAKE_KEY: "test-key", QUANT_DATABASE_URL: db.url,
    AGENT_RUNS_DIR: join(dir, "runs"), AGENT_MODEL_FILE: join(dir, "model.json"), AGENT_SKILLS_DIR: join(HERE, "skills"),
    AGENT_MCP_COMMAND: JSON.stringify(["uv", "run", "--project", REPO, "python", join(HERE, "fake_mcp.py")]),
    ...extraEnv,
  };
  const start = (...args: string[]) => {
    const child = spawn("node", [join(HERE, "../src/cli.ts"), ...args], { env });
    t.after(() => child.kill("SIGKILL")); // 断言失败时别留下等输入的 chat
    let out = "";
    child.stdout.on("data", (d) => (out += d));
    child.stderr.on("data", (d) => (out += d));
    const done = new Promise<{ code: number | null; out: string }>((r) => child.on("close", (code) => r({ code, out })));
    return { child, done, out: () => out };
  };
  const read = (name: string) => (existsSync(join(dir, name)) ? readFileSync(join(dir, name), "utf8") : "");
  return {
    dir, db, llm, env, start,
    cli: (...args: string[]) => start(...args).done,
    calls: () => read("calls.log").split("\n").filter(Boolean),
    store: () => JSON.parse(read("store.json") || "[]") as string[],
  };
}

export async function until(check: () => boolean | Promise<boolean>, ms = 20_000) {
  for (const end = Date.now() + ms; Date.now() < end;) {
    if (await check()) return;
    await new Promise((r) => setTimeout(r, 50));
  }
  throw new Error("等超时了");
}
