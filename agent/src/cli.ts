// 命令行：
//   agent run --skill <技能> [--run <编号>] [--cap <美元>] "<任务>"   新建一次运行并提交任务
//   agent chat <编号>                 在一次运行里接着对话，一行一句
//   agent resume <编号>               接着跑没跑完的（比如进程被杀过）
//   agent allow <编号> --limit <美元>  提高预算上限，叫醒等预算的调用并接着跑
//   agent wake                        把因为当天总额用完停下的运行叫醒接着跑（额度没恢复就什么都不做，给定时任务用）
//   agent list                        列出所有运行
//   agent export <编号>               把会话记录导入 Postgres（重复导入不重复计）
// 退出码：0 跑完；1 出错；3 停在预算上（单次上限等 allow，当天总额等 wake）。
import { spawnSync } from "node:child_process";
import { createHash, randomBytes } from "node:crypto";
import { existsSync, readdirSync } from "node:fs";
import { createInterface } from "node:readline/promises";
import { parseArgs } from "node:util";
import { allow, cx, DAY, openRun, readMeta, type Run, settingsFromEnv, writeMeta } from "./agent.ts";
import { exportRun } from "./export.ts";
import { dollars, openLedger } from "./ledger.ts";

const s = settingsFromEnv();
const { values: opt, positionals: [command, ...rest] } = parseArgs({
  allowPositionals: true,
  options: { skill: { type: "string" }, run: { type: "string" }, cap: { type: "string", default: "2" }, limit: { type: "string" } },
});

function fail(message: string): never {
  console.error(message);
  process.exit(1);
}

async function lastAnswer(run: Run): Promise<string> {
  const page = await run.root.entries({}, 30, undefined, cx);
  for (const entry of page.items) {
    const message: any = entry.model?.[0];
    if (message?.role !== "assistant") continue;
    const text = (message.content as any[]).filter((c) => c.type === "text").map((c) => c.text).join("");
    if (text) return text;
  }
  return "";
}

/**
 * 等这几个问题都有结果，或者所有活着的任务都在等信号（停在预算上）。返回退出码，没答成就抛错。
 * stay：答完还要接着聊，不等后台的压缩。
 */
async function settle(run: Run, submissions: any[], stay = false): Promise<number> {
  run.start();
  let settled: any[] | undefined;
  // 没有问题要等，就等内核空下来（比如只剩工具在跑）。
  (submissions.length ? Promise.all(submissions.map((x) => x.wait(cx))) : run.h.waitForIdle(cx).then(() => []))
    .then((r: any[]) => { settled = r; })
    .catch(() => {}); // 停在预算上退出时，这个还在等的 promise 会因为关闭而失败，属于正常
  while (!settled) {
    await new Promise((r) => setTimeout(r, 100));
    // 停在门口的调用不算「空闲」，waitForIdle 等不到它。没有任务在跑、也没有定时要醒的，又有任务在睡，就是在等信号。
    const wake = run.h.wake();
    if (!wake.active && wake.at === undefined && (await run.h.inspect(cx)).tasks.some((t: any) => t.state.kind === "sleeping")) break;
  }
  if (!settled && run.budgetError()) throw new Error(`查不了预算，先停下（修好后用 agent resume ${run.id} 接着跑）：${run.budgetError()!.message}`);
  const bad = settled?.find((r) => r.status !== "done");
  if (settled && !bad) console.log(await lastAnswer(run));
  if (!stay || bad) await run.quiet();
  const cost = dollars(await run.cost());
  if (!settled) {
    const meta = readMeta(s, run.id);
    if (meta.parked.some((p) => p.key !== DAY))
      console.log(`停在预算上：已花 ${cost} 美元，上限 ${meta.cap}。继续请运行 agent allow ${run.id} --limit <新上限>`);
    else console.log(`停在预算上：已花 ${cost} 美元，当天的总预算用完了。UTC 零点后 agent wake 会接着跑`);
    return 3;
  }
  if (bad) {
    for (const r of run.reports.slice(-3)) console.error(r.slice(0, 500));
    const detail = typeof bad.detail === "string" ? bad.detail : JSON.stringify(bad.detail ?? "");
    throw new Unanswered(`没跑完：${bad.reason ?? bad.status} ${detail.slice(0, 500)}（已花 ${cost} 美元）。解决后用 agent chat ${run.id} 再问一句`);
  }
  console.log(`（运行 ${run.id}，已花 ${cost} 美元）`);
  return 0;
}

/** 内核已经放弃的一问（重试用完、Key 不对等）。resume 接不了，只能再问一句。 */
class Unanswered extends Error {}

/** 接着跑上次没答完的问题。 */
async function carryOn(run: Run): Promise<number> {
  const { failed } = readMeta(s, run.id);
  const live = (await run.h.inspect(cx)).submissions.filter((x: any) => x.type !== "write"); // write 是压缩写回的摘要
  const submissions = await Promise.all(live.map((x: any) => run.h.submission(x.id, cx)));
  run.start();
  run.h.resume();
  if (!live.length && failed?.ended) { // 上次那一问已经失败，别把更早的回答当成这次的结果报成功
    await run.quiet();
    await run.cost();
    throw new Unanswered(failed.why);
  }
  return await settle(run, submissions);
}

/** 用完一定关掉；跑过的话把成败记在运行旁边，agent list 能看到。 */
async function using(run: Run, body: () => Promise<number>): Promise<number> {
  const note = (failed?: { why: string; ended: boolean }) => { if (run.started()) writeMeta(s, run.id, { ...readMeta(s, run.id), failed }); };
  try {
    const code = await body();
    note();
    return code;
  } catch (e) {
    note({ why: (e as Error).message, ended: e instanceof Unanswered });
    throw e;
  } finally { await run.close(); }
}

const ask = (run: Run, text: string) =>
  // requestId 取任务内容的哈希：同一句话重复提交（比如脚本重跑）只算一次。
  run.root.submit({ type: "input", content: text, requestId: createHash("sha1").update(text).digest("hex").slice(0, 16) }, cx);

const runIds = () => (existsSync(s.runsDir) ? readdirSync(s.runsDir) : []).filter((f) => f.endsWith(".json")).map((f) => f.slice(0, -5)).sort();

/** 逐个叫醒停在当天总额上的运行。每个起一个 resume 子进程，一个出错不影响别的。 */
async function wake(): Promise<number> {
  const waiting = () => runIds().filter((id) => readMeta(s, id).parked.some((p) => p.key === DAY));
  const ledger = await openLedger();
  let failed = 0;
  try {
    for (const id of waiting()) {
      const { today, daily } = await ledger.totals("");
      if (today >= daily) { console.log(`当天的总预算还没恢复：已花 ${dollars(today)} 美元，上限 ${dollars(daily)}`); break; }
      if (!waiting().includes(id)) continue; // 前面的跑了很久，这个可能已经被人手动接着跑了
      console.log(`叫醒 ${id}`);
      const { status } = spawnSync(process.execPath, [import.meta.filename, "resume", id], { stdio: "inherit" });
      if (status === 0 || status === 3) continue;
      console.error(`${id} 叫醒后没跑完，原因见上；以后的 wake 不一定再碰它，要人看一下`);
      failed++;
    }
  } finally { await ledger.close(); }
  return failed ? 1 : 0;
}

async function main(): Promise<number> {
  if (command === "wake") return await wake();
  if (command === "list") {
    for (const id of runIds()) {
      const meta = readMeta(s, id);
      console.log(`${id}\t${meta.skill}\t上限 ${meta.cap}\t${meta.failed ? meta.failed.why.split("\n")[0].slice(0, 200) : meta.parked.some((p) => p.key !== DAY) ? "等预算" : meta.parked.length ? "等明天的额度" : ""}`);
    }
    return 0;
  }
  if (command === "run") {
    if (!opt.skill || rest.length !== 1) fail('用法：agent run --skill <技能> [--run <编号>] [--cap <美元>] "<任务>"');
    const id = opt.run ?? `${new Date().toISOString().slice(0, 19).replace(/[-:T]/g, "")}-${randomBytes(2).toString("hex")}`;
    const run = await openRun(s, id, { skill: opt.skill, cap: Number(opt.cap) });
    return await using(run, async () => settle(run, [await ask(run, rest[0])]));
  }
  const id = rest[0] ?? fail(`用法见 agent/src/cli.ts 开头`);
  if (command === "export") {
    const run = await openRun(s, id);
    try { console.log(`导入 ${await exportRun(run)} 条`); return 0; } finally { await run.close(); }
  }
  const run = await openRun(s, id);
  return await using(run, async () => {
    if (command === "resume") return await carryOn(run);
    if (command === "allow") {
      const woken = await allow(s, run, Number(opt.limit ?? fail("要写 --limit <新上限>")));
      console.log(`上限改为 ${opt.limit}，叫醒 ${woken} 个等预算的调用`);
      return await carryOn(run);
    }
    if (command === "chat") {
      const lines = createInterface({ input: process.stdin, output: process.stdout });
      for (let text; (text = (await lines.question("> ")).trim()) !== "";) {
        const code = await settle(run, [await ask(run, text)], true);
        if (code !== 0) return code;
      }
      await run.quiet();
      await run.cost(); // 最后一句之后才做完的压缩也要入账
      return 0;
    }
    fail(`不认识的命令：${command}`);
  });
}

process.exit(await main().catch((e) => {
  if (!(e instanceof Unanswered)) throw e;
  console.error(e.message); // 不是程序出错，不用打调用栈
  return 1;
}));
