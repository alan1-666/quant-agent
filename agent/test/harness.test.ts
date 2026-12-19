// 用本地假模型测 harness：真的命令行子进程、真的 pi-durable、真的 MCP 协议，只有模型和工具是假的。
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { test } from "node:test";
import pg from "pg";
import { sandbox, until } from "./helpers.ts";

const RUN = ["run", "--skill", "test-skill", "--run", "r1"];

test("模型只看得到白名单里的工具，叫名单外的工具等于叫一个不存在的工具", async (t) => {
  const s = await sandbox(t, [["list_datasets", {}], ["place_order", { symbol: "BTC" }], ["submit_candidate", { source: "A" }], "做完了"]);
  const r = await s.cli(...RUN, "--cap", "100", "研究一下动量");
  assert.equal(r.code, 0, r.out);
  assert.match(r.out, /做完了/);
  assert.deepEqual(s.llm.toolsSeen()[0], ["get_job", "list_datasets", "submit_candidate"]); // 服务有四个工具，技能只点了三个
  assert.deepEqual(s.calls().filter((c) => c.startsWith("place_order")), []);
  const third = JSON.stringify(s.llm.requests()[2].messages);
  assert.match(third, /place_order/); // 模型收到了这次调用的报错，而不是被悄悄吞掉
  assert.match(JSON.stringify(s.llm.requests()[0].messages), /SKILL-BODY-MARKER/); // 技能正文进了系统提示词
  assert.deepEqual(s.store(), ["A"]);
});

test("超预算就停下，进程退出；不批准不动，批准后接着跑完", async (t) => {
  // 每次请求 0.525 美元，上限 1.2：第三次请求之后超了，第三个工具调用停在门口。
  const s = await sandbox(t, [["list_datasets", {}], ["list_datasets", {}], ["submit_candidate", { source: "A" }], "做完了"]);
  const first = await s.cli(...RUN, "--cap", "1.2", "研究一下动量");
  assert.equal(first.code, 3, first.out);
  assert.match(first.out, /停在预算上：已花 1\.5750 美元，上限 1\.2/);
  assert.deepEqual(s.store(), []);
  assert.equal(s.llm.requests().length, 3);

  const again = await s.cli("resume", "r1"); // 没批准就重开：还是停着，一次模型都不调
  assert.equal(again.code, 3, again.out);
  assert.equal(s.llm.requests().length, 3);
  assert.match((await s.cli("list")).out, /r1\ttest-skill\t上限 1\.2\t等预算/);

  const low = await s.cli("allow", "r1", "--limit", "1.2");
  assert.equal(low.code, 1, low.out);
  assert.match(low.out, /新上限要高于现在的 1\.2/);

  const ok = await s.cli("allow", "r1", "--limit", "5");
  assert.equal(ok.code, 0, ok.out);
  assert.match(ok.out, /叫醒 1 个等预算的调用[\s\S]*做完了/);
  assert.deepEqual(s.store(), ["A"]);
  assert.equal(s.llm.requests().length, 4);
});

test("工具执行到一半强杀进程，重开后自动跑完：不多调模型，提交只有一条", async (t) => {
  const s = await sandbox(t, [["submit_candidate", { source: "A" }], "做完了"], { FAKE_MCP_SLEEP: "3" });
  const running = s.start(...RUN, "--cap", "100", "研究一下动量");
  await until(() => s.calls().includes("submit_candidate start A"));
  running.child.kill("SIGKILL");
  assert.notEqual((await running.done).code, 0);
  assert.equal(s.llm.requests().length, 1);

  const r = await s.cli("resume", "r1");
  assert.equal(r.code, 0, r.out);
  assert.match(r.out, /做完了/);
  assert.equal(s.llm.requests().length, 2); // 只多了「拿到工具结果后」的那一次
  assert.equal(s.calls().filter((c) => c === "submit_candidate start A").length, 2); // 工具确实重放了一次
  assert.deepEqual(s.store(), ["A"]); // 服务端按内容去重，所以只有一条
});

test("同样的调用连续失败三次后不再执行", async (t) => {
  const s = await sandbox(t, [["get_job", { job_id: 7 }], ["get_job", { job_id: 7 }], ["get_job", { job_id: 7 }], ["get_job", { job_id: 7 }], ["get_job", { job_id: 7 }], "查不到"]);
  const r = await s.cli(...RUN, "--cap", "100", "查任务 7");
  assert.equal(r.code, 0, r.out);
  assert.equal(s.calls().filter((c) => c === "get_job 7").length, 3);
  assert.match(JSON.stringify(s.llm.requests()[4].messages), /连续失败 3 次/);
});

test("导出两次，条目和费用都不重复", { skip: !process.env.QUANT_DATABASE_URL && "需要 Postgres：设置 QUANT_DATABASE_URL" }, async (t) => {
  const base = process.env.QUANT_DATABASE_URL!;
  const schema = `test_${Math.random().toString(16).slice(2, 14)}`;
  const admin = new pg.Client({ connectionString: base });
  await admin.connect();
  await admin.query(`create schema ${schema}`);
  t.after(async () => { await admin.query(`drop schema ${schema} cascade`); await admin.end(); });
  const url = `${base}${base.includes("?") ? "&" : "?"}options=-c%20search_path%3D${schema}`;
  const s = await sandbox(t, [["list_datasets", {}], ["get_job", { job_id: 7 }], "做完了"], { QUANT_DATABASE_URL: url });
  assert.equal((await s.cli(...RUN, "--cap", "100", "研究一下动量")).code, 0);

  const first = await s.cli("export", "r1");
  assert.match(first.out, /导入 [1-9]\d* 条/, first.out);
  assert.match((await s.cli("export", "r1")).out, /导入 0 条/);
  const totals = await admin.query(`select count(*)::int as n, sum(cost)::float as cost, sum(input_tokens)::int as tokens from ${schema}.agent_entry`);
  assert.equal(totals.rows[0].cost, 1.575); // 三次模型请求，每次 0.525
  assert.equal(totals.rows[0].tokens, 300_000);
  const tools = await admin.query(`select tool, is_error from ${schema}.agent_entry where kind = 'pi.tool-result' order by entry_id`);
  assert.deepEqual(tools.rows, [{ tool: "list_datasets", is_error: false }, { tool: "get_job", is_error: true }]);
  assert.equal((await admin.query(`select distinct skill from ${schema}.agent_entry`)).rows[0].skill, "test-skill");
});

const REPO = resolve(import.meta.dirname, "../..");
const hasRealStack = !!process.env.QUANT_DATABASE_URL && existsSync(join(REPO, "build/release/apps/backtest/backtest")) &&
  existsSync(join(REPO, "data/col/binance_um/BTCUSDT")) && spawnSync("cargo", ["--version"]).status === 0;

test("接真实的 MCP 服务：正式技能的工具名单对得上，提交种子策略并回测", { skip: !hasRealStack && "需要 Postgres、Rust 工具链、编好的回测程序和本机行情" }, async (t) => {
  const base = process.env.QUANT_DATABASE_URL!;
  const schema = `test_${Math.random().toString(16).slice(2, 14)}`;
  const admin = new pg.Client({ connectionString: base });
  await admin.connect();
  await admin.query(`create schema ${schema}`);
  t.after(async () => { await admin.query(`drop schema ${schema} cascade`); await admin.end(); });
  const seed = readFileSync(join(REPO, "strategies/seed/src/lib.rs"), "utf8");
  const s = await sandbox(t, [
    ["list_datasets", {}],
    ["submit_candidate", { source: seed }],
    ["start_backtest", { candidate_id: 1, date_from: "2026-03-01", date_to: "2026-06-01" }],
    ["start_backtest", { candidate_id: 1, date_from: "2026-03-01", date_to: "2026-09-01" }],
    "看完了",
  ], {
    QUANT_DATABASE_URL: `${base}${base.includes("?") ? "&" : "?"}options=-c%20search_path%3D${schema}`,
    AGENT_SKILLS_DIR: join(REPO, "agent/skills"),
    QUANT_RUNS_DIR: join(mkdtempSync(join(tmpdir(), "agent-jobs-"))),
    AGENT_MCP_COMMAND: JSON.stringify(["uv", "run", "--directory", REPO, "python", "-m", "research.mcp_server"]),
  });
  const child = s.start("run", "--skill", "strategy-research", "--run", "real", "--cap", "100", "把种子策略回测一下");
  const r = await child.done;
  assert.equal(r.code, 0, r.out);
  assert.equal(s.llm.toolsSeen()[0].length, 8);
  const results = s.llm.requests()[4].messages.filter((m: any) => m.role === "tool").map((m: any) => JSON.stringify(m.content));
  assert.match(results[0], /BTCUSDT/);
  assert.match(results[1], /built/);
  assert.match(results[2], /sharpe/);
  assert.match(results[3], /2026-06-01/); // 越过锁箱的那次被服务端拒绝，报错原样到了模型手里
  assert.ok(results.every((x: string) => x.length < 20_000));
  assert.equal((await admin.query(`select count(*)::int as n from ${schema}.backtest`)).rows[0].n, 1);
});
