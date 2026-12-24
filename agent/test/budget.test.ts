// 预算、恢复和接 Claude：假模型每收到一个请求就记一条，「有没有多发请求」直接数它收到几条。
import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { test } from "node:test";
import pg from "pg";
import { reply } from "../src/agent.ts";
import { micros, pricer } from "../src/ledger.ts";
import { sandbox, until } from "./helpers.ts";

// 用英文：Linux 上单个命令行参数最长 128 KB，同样字数的中文是三倍字节，进程起不来
const LONG = "Long. ";

const run = (id: string, ...rest: string[]) => ["run", "--skill", "test-skill", "--run", id, ...rest];
const EXAMPLES = JSON.parse(readFileSync(join(import.meta.dirname, "../model.example.json"), "utf8"));
type Sandbox = Awaited<ReturnType<typeof sandbox>>;

/** 在已有的运行里再问一句。 */
function chat(s: Sandbox, text: string) {
  const p = s.start("chat", "r1");
  p.child.stdin.write(text + "\n");
  return p;
}
const meta = (s: Sandbox) => JSON.parse(readFileSync(join(s.dir, "runs/r1.json"), "utf8"));

test("费用按整数算：和手算的一致，不足一微美元进位，价格不全就报错", () => {
  assert.equal(micros("0.525", ""), 525_000n);
  assert.equal(micros(0.2, ""), 200_000n);
  for (const bad of [undefined, null, "", "-1", NaN, 1e-7, "1e3", "0.0000001"]) assert.throws(() => micros(bad, "价格"));
  const none = { input: 0, output: 0, cacheRead: 0, cacheWrite: 0 };
  // Opus 5.6：输入 4、输出 20、缓存读 0.2、缓存写 5（一小时的按输入价两倍，即 8）
  const opus = pricer(EXAMPLES["anthropic-messages"].cost, true);
  // 1000×4 + 200×20 + 50000×0.2 + 3000×5 = 4000 + 4000 + 10000 + 15000 微美元
  assert.equal(opus({ input: 1000, output: 200, cacheRead: 50_000, cacheWrite: 3000 }), 33_000n);
  assert.equal(opus({ ...none, cacheWrite: 3000, cacheWrite1h: 1000 }), 18_000n); // 2000×5 + 1000×8
  assert.equal(opus({ ...none, cacheRead: 1 }), 1n); // 0.2 微美元，进到 1
  // Haiku 5.5：提示超过 10 万 token，整次请求换一档价
  const haiku = pricer({ input: 0.1, output: 0.5, cacheRead: 0.01, cacheWrite: 0.125,
    tiers: [{ inputTokensAbove: 100_000, input: 0.5, output: 2.5, cacheRead: 0.05, cacheWrite: 0.625 }] }, true);
  assert.equal(haiku({ ...none, input: 100_000, output: 1000 }), 10_500n); // 100000×0.1 + 1000×0.5
  assert.equal(haiku({ ...none, input: 60_000, cacheRead: 40_001 }), 32_001n); // 30000 + 2000.05，进位
  assert.throws(() => pricer(undefined, false), /cost\.input/);
  assert.throws(() => pricer({ input: 5, output: 25 }, false), /cost\.cacheRead/);
  assert.throws(() => pricer({ input: 0, output: 25, cacheRead: 0, cacheWrite: 0 }, false), /cost\.input 不能是 0/);
  assert.throws(() => pricer({ input: 5, output: 25, cacheRead: 0, cacheWrite: 0 }, true), /cost\.cacheRead 不能是 0/);
});

test("没有账本、没有价格、没有 Key：都不启动，一次模型都不调", async (t) => {
  const cases: [RegExp, Record<string, string>, Record<string, unknown>][] = [
    [/没有设置 QUANT_DATABASE_URL/, { QUANT_DATABASE_URL: "" }, {}],
    [/模型单价 cost\.input/, {}, { cost: undefined }],
    [/费用未知/, {}, { cost: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0 } }],
    [/只支持 openai-completions、anthropic-messages/, {}, { api: "openai-responses" }],
    [/没有设置环境变量 ANTHROPIC_API_KEY/, { ANTHROPIC_API_KEY: "" }, EXAMPLES["anthropic-messages"]],
  ];
  for (const [message, env, model] of cases) {
    const s = await sandbox(t, ["不该问到我"], env, { model });
    const r = await s.cli(...run("r1", "研究一下动量"));
    assert.equal(r.code, 1, r.out);
    assert.match(r.out, message);
    assert.equal(s.llm.requests().length, 0);
  }
});

test("单次上限用完后再问一句：一次请求都不发；强杀、重开都一样；批准后只发一次", async (t) => {
  const s = await sandbox(t, ["第一个回答", "第二个回答"]);
  assert.equal((await s.cli(...run("r1", "--cap", "0.5", "第一问"))).code, 0); // 花了 0.525，没有工具调用，工具门没机会拦
  assert.equal(s.llm.requests().length, 1);

  // 两次强杀，一次在休眠落盘前，一次在落盘后。锁住账本表，进程就停在查合计那一步，时机不靠运气。
  const asleep = () => {
    const db = new DatabaseSync(join(s.dir, "runs/r1.sqlite"), { readOnly: true });
    try { return db.prepare("select 1 from tasks where status = 'sleeping' and record like '%quant.budget%'").all().length; } finally { db.close(); }
  };
  const lock = "begin; lock table llm_usage in access exclusive mode";
  const queued = (n: number) => until(async () =>
    (await s.db.admin.query("select 1 from pg_locks where not granted and relation = 'llm_usage'::regclass")).rowCount === n);
  const second = new pg.Client({ connectionString: s.db.url });
  await second.connect();
  t.after(() => second.end());
  for (const when of ["落盘前", "落盘后"]) {
    const p = s.start("chat", "r1");
    await until(() => p.out().includes("> "));
    await s.db.admin.query(lock);
    p.child.stdin.write("第二问\n"); // 第二轮是同一句话，内核按内容认得，只是接着跑
    await queued(1); // 预算门正在等账本
    if (when === "落盘后") {
      const next = second.query(lock); // 排在它后面：放它查完这一次，下一次（退出前算合计）又停住
      await queued(2);
      await s.db.admin.query("rollback");
      await next;
      await until(() => asleep() === 1);
    }
    assert.equal(asleep(), when === "落盘后" ? 1 : 0);
    assert.equal(meta(s).parked.length, when === "落盘后" ? 1 : 0);
    p.child.kill("SIGKILL");
    assert.equal((await p.done).code, null); // 确实是被杀的，不是自己先退出了
    await (when === "落盘后" ? second : s.db.admin).query("rollback");
    assert.equal(s.llm.requests().length, 1);
  }
  const stopped = await s.cli("resume", "r1");
  assert.equal(stopped.code, 3, stopped.out);
  assert.match(stopped.out, /停在预算上：已花 0\.5250 美元，上限 0\.5。继续请运行 agent allow r1/);
  assert.equal(s.llm.requests().length, 1);

  const ok = await s.cli("allow", "r1", "--limit", "5");
  assert.equal(ok.code, 0, ok.out);
  assert.match(ok.out, /叫醒 1 个等预算的调用[\s\S]*第二个回答/);
  assert.equal(s.llm.requests().length, 2);
  assert.equal((await s.cli("resume", "r1")).code, 0);
  assert.equal(s.llm.requests().length, 2); // 重开不会再发一遍
  assert.deepEqual(await s.db.spent(), { n: 2, usd: "1.050000" });
});

test("批准写了一半就死：新上限已经落盘、信号还没发，重开后照样接着跑，只发一次", async (t) => {
  const s = await sandbox(t, ["第一个回答", "第二个回答"]);
  await s.cli(...run("r1", "--cap", "0.5", "第一问"));
  const p = chat(s, "第二问");
  assert.equal((await p.done).code, 3);
  writeFileSync(join(s.dir, "runs/r1.json"), JSON.stringify({ ...meta(s), cap: 5, parked: [] })); // allow 第一步做完时的样子
  const r = await s.cli("resume", "r1");
  assert.equal(r.code, 0, r.out);
  assert.match(r.out, /第二个回答/);
  assert.equal(s.llm.requests().length, 2);
});

test("当天总额用完就停；当天 wake 不动，第二天 wake 接着跑；停在单次上限上的不归 wake 管", async (t) => {
  const s = await sandbox(t, [["list_datasets", {}], ["list_datasets", {}], "做完了", ["list_datasets", {}], "做完了"]);
  await s.db.daily("1");
  const first = await s.cli(...run("r1", "--cap", "100", "研究一下动量"));
  assert.equal(first.code, 3, first.out);
  assert.match(first.out, /已花 1\.0500 美元，当天的总预算用完了/);
  assert.match((await s.cli("list")).out, /等明天的额度/);

  const today = await s.cli("wake");
  assert.equal(today.code, 0, today.out);
  assert.match(today.out, /还没恢复：已花 1\.0500 美元，上限 1\.0000/);
  assert.equal((await s.cli("allow", "r1", "--limit", "200")).code, 3); // 提高单次上限也绕不过当天总额
  // 另起一次运行也一样：总额是所有运行共用的
  assert.equal((await s.cli(...run("r2", "--cap", "100", "别的事"))).code, 3);
  assert.equal(s.llm.requests().length, 2);

  await s.db.shift("1 day");
  const next = await s.cli("wake");
  assert.equal(next.code, 0, next.out);
  assert.match(next.out, /叫醒 r1[\s\S]*做完了[\s\S]*叫醒 r2/); // 都接着跑了
  assert.equal(s.llm.requests().length, 4); // r1 一次；r2 一次，之后第二天的额度又用完
  assert.deepEqual(await s.db.spent(), { n: 4, usd: "2.100000" });

  await s.db.shift("2 days");
  assert.equal((await s.cli("wake")).code, 0);
  assert.equal(s.llm.requests().length, 5);
  assert.equal((await s.cli("wake")).out, ""); // 没有要叫醒的

  await s.db.daily("1000");
  const capped = await s.cli(...run("r3", "--cap", "0.5", "再来一次"));
  assert.equal(capped.code, 0, capped.out); // 脚本最后一步是直接回答，花超了但没有后续请求
  const again = s.start("chat", "r3");
  again.child.stdin.write("再问\n");
  assert.equal((await again.done).code, 3);
  await s.db.shift("3 days");
  assert.equal((await s.cli("wake")).out, "");
  assert.equal(s.llm.requests().length, 6);
});

test("两个进程同时跑：最多超出「在途请求数 × 单次费用」", async (t) => {
  // 假模型攒够两个请求才一起回复，造出最坏的情况：两边查账本时都还没人花钱。
  const s = await sandbox(t, [["list_datasets", {}]], {}, { hold: 2 });
  await s.db.daily("0.5");
  const both = await Promise.all([s.cli(...run("a", "--cap", "100", "一")), s.cli(...run("b", "--cap", "100", "二"))]);
  for (const r of both) assert.equal(r.code, 3, r.out);
  assert.equal(s.llm.requests().length, 2);
  assert.deepEqual(await s.db.spent(), { n: 2, usd: "1.050000" }); // 0.5 的额度，两个在途请求各 0.525
});

test("跑到一半账本断了：停下报错，不再调模型；恢复后接着跑", async (t) => {
  const s = await sandbox(t, [["submit_candidate", { source: "A" }], "做完了"], { FAKE_MCP_SLEEP: "2" });
  const p = s.start(...run("r1", "研究一下动量"));
  await until(() => s.calls().includes("submit_candidate start A"));
  const cut = await s.db.admin.query("select pg_terminate_backend(pid) from pg_locks where locktype = 'advisory' and classid::bigint = hashtext($1)::bigint & 4294967295", [s.db.schema]);
  assert.equal(cut.rowCount, 1);
  const r = await p.done;
  assert.equal(r.code, 1, r.out);
  assert.match(r.out, /查不了预算，先停下/);
  assert.equal(s.llm.requests().length, 1);
  const again = await s.cli("resume", "r1");
  assert.equal(again.code, 0, again.out);
  assert.equal(s.llm.requests().length, 2);
  assert.deepEqual(await s.db.spent(), { n: 2, usd: "1.050000" });
});

test("同一次运行不能两个进程一起开；用过的编号不能再新建", async (t) => {
  const s = await sandbox(t, [["submit_candidate", { source: "A" }], "做完了"], { FAKE_MCP_SLEEP: "3" });
  const p = s.start(...run("r1", "研究一下动量"));
  await until(() => s.calls().includes("submit_candidate start A"));
  assert.match((await s.cli("resume", "r1")).out, /运行 r1 正在别的进程里跑/);
  assert.equal((await p.done).code, 0);
  const elsewhere = await s.start(...run("r1", "研究一下动量")).done; // 会话还在：接着同一次运行，任务内容一样只算一次
  assert.equal(elsewhere.code, 0, elsewhere.out);
  s.env.AGENT_RUNS_DIR = join(s.dir, "runs2");
  assert.match((await s.cli(...run("r1", "研究一下动量"))).out, /账本里已经有编号 r1 的花费/);
  assert.equal(s.llm.requests().length, 2);
});

test("模型不报用量：算不出费用，停下报错，不当成 0", async (t) => {
  const s = await sandbox(t, [["list_datasets", {}], "做完了"], {}, { usage: false });
  const r = await s.cli(...run("r1", "研究一下动量"));
  assert.equal(r.code, 1, r.out);
  assert.match(r.out, /没有报用量，算不出费用/);
  assert.equal(s.llm.requests().length, 1);
});

test("压缩上下文的模型调用也过预算门、也入账", async (t) => {
  const s = await sandbox(t, ["第一个回答", "摘要", "第二个回答"], {}, { model: { contextWindow: 110_000 } });
  assert.equal((await s.cli(...run("r1", "--cap", "0.5", "第一问"))).code, 0);
  // 第二问很长，上下文放不下，内核要先调一次模型把旧内容压成摘要。
  const stopped = await s.cli(...run("r1", LONG.repeat(20_000)));
  assert.equal(stopped.code, 3, stopped.out);
  assert.equal(s.llm.requests().length, 1); // 压缩的请求也没发
  const ok = await s.cli("allow", "r1", "--limit", "100");
  assert.equal(ok.code, 0, ok.out);
  assert.match(ok.out, /第二个回答/);
  assert.equal(s.llm.requests().length, 3);
  const { rows } = await s.db.admin.query("select entry_id from llm_usage");
  assert.equal(rows.length, 3);
  assert.equal(rows.filter((r: any) => r.entry_id.startsWith("compaction-")).length, 1);
  assert.deepEqual(meta(s).unrecorded, []);
});

test("Anthropic 接口：带工具调用走通一轮，开了提示缓存，费用按缓存单价算", async (t) => {
  const s = await sandbox(t, [["list_datasets", {}], "做完了"], { ANTHROPIC_API_KEY: "test-key" }, { model: EXAMPLES["anthropic-messages"] });
  const r = await s.cli(...run("r1", "--cap", "1", "研究一下动量"));
  assert.equal(r.code, 0, r.out);
  assert.match(r.out, /做完了/);
  assert.deepEqual(s.calls().filter((c) => c === "list_datasets"), ["list_datasets"]);

  const [one, two] = s.llm.requests() as any[];
  assert.equal(s.llm.requests().length, 2);
  assert.equal(one._key, "test-key");
  assert.equal(one.model, "claude-opus-5-6");
  assert.deepEqual(one.tools.map((x: any) => x.name).sort(), ["get_job", "list_datasets", "submit_candidate"]);
  // 缓存断点：系统提示词、最后一个工具、最后一条消息
  assert.ok(one.system.at(-1).cache_control);
  assert.ok(one.tools.at(-1).cache_control);
  assert.ok(two.messages.at(-1).content.at(-1).cache_control);
  // 这个模型的思考关不掉，发 disabled、temperature 会回 400
  assert.notEqual(one.thinking?.type, "disabled");
  assert.equal(one.temperature, undefined);
  const use = two.messages.flatMap((m: any) => m.content).find((c: any) => c.type === "tool_use");
  const result = two.messages.flatMap((m: any) => m.content).find((c: any) => c.type === "tool_result");
  assert.equal(result.tool_use_id, use.id);
  assert.match(JSON.stringify(result.content), /BTCUSDT/);

  // 第一次：7×4 + 50×20 + 2000×5 = 11028；第二次：7×4 + 50×20 + 2000×0.2 + 300×5 = 2928（微美元）
  const { rows } = await s.db.admin.query("select model, prompt_tokens::int, output_tokens::int, cost_usd from llm_usage order by entry_id::int");
  assert.deepEqual(rows, [
    { model: "anthropic/claude-opus-5-6", prompt_tokens: 2007, output_tokens: 50, cost_usd: "0.011028" },
    { model: "anthropic/claude-opus-5-6", prompt_tokens: 2307, output_tokens: 50, cost_usd: "0.002928" },
  ]);
});

test("模型的 Key 不会传给工具服务", async (t) => {
  const s = await sandbox(t, ["做完了"]);
  assert.equal((await s.cli(...run("r1", "研究一下动量"))).code, 0);
  assert.equal((s.llm.requests()[0] as any).model, "fake");
  assert.deepEqual(s.calls().filter((c) => c.includes("Key")), []);
});

test("失败的请求算不算钱：只有确定没计费的才不记，说不准的都按断在半路算", () => {
  const none = { input: 0, output: 0, cacheRead: 0, cacheWrite: 0 };
  const state = (m: any) => reply("1", { stopReason: "error", content: [], usage: none, ...m }).state;
  assert.equal(state({ errorMessage: '401: {"message":"x"}' }), "rejected");
  assert.equal(state({ errorMessage: "529 overloaded" }), "rejected");
  assert.equal(state({ errorMessage: "Connection error.: connect ECONNREFUSED 127.0.0.1:1" }), "rejected");
  assert.equal(state({ errorMessage: "Connection error.: read ECONNRESET" }), "cut"); // 请求发出去了，对方可能已经在算
  assert.equal(state({ errorMessage: "Request timed out." }), "cut");
  assert.equal(state({ errorMessage: "500 oops", responseId: "x" }), "cut");
  assert.equal(state({ errorMessage: "500 oops", content: [{ type: "text", text: "半句" }] }), "cut");
  assert.equal(state({ stopReason: "aborted", content: [{ type: "text", text: "半句" }] }), "cut"); // 流到一半进程被杀，重开时落下的
  assert.equal(state({ usage: { ...none, input: 7, output: 1 } }), "cut"); // 只有开头那次用量
  assert.equal(state({ usage: { ...none, input: 7, output: 50 }, rawStopReason: "refusal" }), "done");
  assert.equal(state({ stopReason: "stop" }), "done"); // 答完了却没用量，入账时报错
});

test("回复断在半路：按上限入账，单次上限拦得住内核的重试", async (t) => {
  const s = await sandbox(t, [{ cut: "说到一半" }]);
  const r = await s.cli(...run("r1", "--cap", "0.5", "第一问"));
  assert.equal(r.code, 3, r.out);
  assert.match(r.out, /断在半路，真实用量不知道，按上限记 0\.\d{4} 美元/);
  // 每次至少 8000 输出 × 25 = 0.2 美元，输入再加几分钱：第二次之后就过了 0.5
  assert.equal(s.llm.requests().length, 2);
  const { rows } = await s.db.admin.query("select cost_usd::float as usd from llm_usage");
  assert.equal(rows.length, 2);
  for (const { usd } of rows) assert.ok(usd > 0.25 && usd < 0.35, String(usd));
});

test("回复流到一半进程被杀：重开后自动重发一次，断掉的那次按上限入账", async (t) => {
  const s = await sandbox(t, [{ cut: "说到一半" }, "做完了"], {}, { cutAfter: 60_000 });
  const p = s.start(...run("r1", "--cap", "100", "第一问"));
  await until(() => s.llm.requests().length === 1);
  await new Promise((r) => setTimeout(r, 1000)); // 内核每 100 毫秒把收到的半句落盘一次
  p.child.kill("SIGKILL");
  await p.done;
  const again = await s.cli("resume", "r1");
  assert.equal(again.code, 0, again.out);
  assert.match(again.out, /断在半路[\s\S]*做完了/);
  assert.equal(s.llm.requests().length, 2);
  const { rows } = await s.db.admin.query("select cost_usd::float as usd from llm_usage order by entry_id::int");
  assert.equal(rows.length, 2);
  assert.ok(rows[0].usd > 0.25 && rows[0].usd < 0.35);
  assert.equal(rows[1].usd, 0.525);
});

test("Anthropic 格式断在半路：输入开头报过，按报的算；输出按上限算", async (t) => {
  const s = await sandbox(t, [{ cut: "说到一半" }, "做完了"], { ANTHROPIC_API_KEY: "test-key" }, { model: EXAMPLES["anthropic-messages"] });
  const r = await s.cli(...run("r1", "--cap", "5", "第一问"));
  assert.equal(r.code, 0, r.out);
  const { rows } = await s.db.admin.query("select cost_usd from llm_usage order by entry_id::int");
  // 第一次：7×4 + 2000×5 + 32000×20 = 650028 微美元；第二次照常
  assert.deepEqual(rows.map((x: any) => x.cost_usd), ["0.650028", "0.002928"]);
});

test("对方直接回错误码：不计费；没答成就退出码 1，list 看得到，resume 不会当成功", async (t) => {
  const s = await sandbox(t, ["第一个回答", { status: 401 }, "第三个回答"]);
  assert.equal((await s.cli(...run("r1", "--cap", "100", "第一问"))).code, 0);
  const bad = await s.cli(...run("r1", "第二问"));
  assert.equal(bad.code, 1, bad.out);
  assert.match(bad.out, /没跑完：model_error.*401/);
  assert.deepEqual(await s.db.spent(), { n: 1, usd: "0.525000" });
  assert.match((await s.cli("list")).out, /没跑完：model_error/);
  const again = await s.cli("resume", "r1");
  assert.equal(again.code, 1, again.out);
  assert.doesNotMatch(again.out, /第一个回答/);
  assert.equal(s.llm.requests().length, 2);
  assert.equal((await s.cli(...run("r1", "第三问"))).code, 0);
  assert.doesNotMatch((await s.cli("list")).out, /没跑完/);
});

test("wake 叫醒后没跑完：退出码 1，list 里有标记", async (t) => {
  const s = await sandbox(t, [["list_datasets", {}], { status: 401 }]);
  await s.db.daily("0.5");
  assert.equal((await s.cli(...run("r1", "--cap", "100", "研究一下动量"))).code, 3);
  await s.db.shift("1 day");
  const r = await s.cli("wake");
  assert.equal(r.code, 1, r.out);
  assert.match(r.out, /叫醒 r1[\s\S]*没跑完：model_error[\s\S]*r1 叫醒后没跑完/);
  assert.match((await s.cli("list")).out, /没跑完：model_error/);
  assert.equal(s.llm.requests().length, 2);
});

test("后台压缩：答完等它做完再退出，花费入账，摘要用得上，下次不再重来", async (t) => {
  const s = await sandbox(t, ["回答"], {}, { summaryAfter: 1500, model: { contextWindow: 145_000 } });
  const summaries = () => s.llm.requests().filter((r: any) => JSON.stringify(r).includes("context summarization assistant")).length;
  assert.equal((await s.cli(...run("r1", "--cap", "100", "开头的问题"))).code, 0);
  assert.equal(summaries(), 0);
  // 上次报了 10.1 万 token，加上这句约 2 万，过了后台线（145000 - 16384 - 32768），没到阻塞线（145000 - 16384）：
  // 发对话请求的同时，另发一个压缩请求
  const second = await s.cli(...run("r1", LONG.repeat(14_000)));
  assert.equal(second.code, 0, second.out);
  assert.match(second.out, /已花 1\.5750 美元/); // 两次对话加一次压缩
  assert.equal(summaries(), 1);
  assert.deepEqual(await s.db.spent(), { n: 3, usd: "1.575000" });
  const p = chat(s, "第三问");
  await until(() => p.out().split("> ").length === 3);
  p.child.stdin.write("\n");
  assert.equal((await p.done).code, 0, p.out());
  assert.equal(summaries(), 1);
  const last: any = s.llm.requests().at(-1);
  assert.match(JSON.stringify(last.messages), /摘要/);
  assert.doesNotMatch(JSON.stringify(last.messages), /开头的问题/); // 已经换成摘要
  assert.deepEqual(await s.db.spent(), { n: 4, usd: "2.100000" });
});
