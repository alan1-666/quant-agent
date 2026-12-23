// 共用账本：每次模型调用花了多少钱记进 llm_usage，发请求前查单次运行和当天的合计。
// 金额一律是「微美元」整数（1 美元 = 1000000），不经过浮点。
import { readFileSync } from "node:fs";
import { join } from "node:path";
import pg from "pg";

// 建表语句只有这一份，和 Python 那边共用。
const SCHEMA = readFileSync(join(import.meta.dirname, "../../research/ledger/schema.sql"), "utf8");

/** 美元（十进制文本，或 JSON 里的数）转微美元。写不成 6 位小数以内的直接报错，不四舍五入。 */
export function micros(value: unknown, what: string): bigint {
  const m = /^(\d+)(?:\.(\d{1,6}))?$/.exec(String(value));
  if (!m) throw new Error(`${what}要写成不超过 6 位小数的非负数，现在是 ${value}`);
  return BigInt(m[1]) * 1_000_000n + BigInt((m[2] ?? "").padEnd(6, "0"));
}

/** 只用来显示。 */
export const dollars = (v: bigint) => (Number(v) / 1e6).toFixed(4);

type Rates = { above: number; input: bigint; output: bigint; cacheRead: bigint; cacheWrite: bigint };
export type Usage = { input: number; output: number; cacheRead: number; cacheWrite: number; cacheWrite1h?: number };

/** 检查模型的单价（每百万 token 多少美元），返回算费用的函数。价格不全就报错：不知道多少钱不能当 0。 */
export function pricer(cost: any, cached: boolean): (u: Usage) => bigint {
  const rates = (r: any, above: number): Rates => {
    const one = (k: string, positive: boolean) => {
      const v = micros(r?.[k], `模型单价 cost.${k} `);
      if (positive && v === 0n) throw new Error(`模型单价 cost.${k} 不能是 0：费用未知就没法管预算`);
      return v;
    };
    return { above, input: one("input", true), output: one("output", true), cacheRead: one("cacheRead", cached), cacheWrite: one("cacheWrite", cached) };
  };
  // 有的模型提示长了整次请求换一档价（tiers），取超过的最高一档。
  const table = [rates(cost, -1), ...(cost.tiers ?? []).map((t: any) => {
    if (!Number.isSafeInteger(t.inputTokensAbove) || t.inputTokensAbove < 0) throw new Error("模型单价 cost.tiers 要写 inputTokensAbove");
    return rates(t, t.inputTokensAbove);
  })].sort((a, b) => b.above - a.above);
  return (u) => {
    const prompt = u.input + u.cacheRead + u.cacheWrite;
    const r = table.find((t) => prompt > t.above)!;
    const long = u.cacheWrite1h ?? 0; // 存一小时的缓存按输入价的两倍收
    const total = BigInt(u.input) * r.input + BigInt(u.output) * r.output + BigInt(u.cacheRead) * r.cacheRead +
      BigInt(u.cacheWrite - long) * r.cacheWrite + BigInt(long) * 2n * r.input;
    return (total + 999_999n) / 1_000_000n; // 单价是每百万 token 的；不足一微美元的进一位，宁可多记
  };
}

export type Charge = { entry: string; model: string; prompt: number; output: number; cost: bigint };
export type Ledger = Awaited<ReturnType<typeof openLedger>>;

export async function openLedger(url = process.env.QUANT_DATABASE_URL) {
  if (!url) throw new Error("没有设置 QUANT_DATABASE_URL：预算按共用账本算，没有账本就不调模型");
  const db = new pg.Client({ connectionString: url, keepAlive: true, connectionTimeoutMillis: 10_000, query_timeout: 30_000 });
  db.on("error", () => {}); // 连接断开的通知。不接住 node 会直接崩；之后每次查询都会报错，由预算门停下来
  await db.connect();
  try {
    // 一条里的多个语句是同一个事务。先拿锁，免得两个进程同时建表撞上。
    await db.query(`select pg_advisory_xact_lock(hashtext('quant.llm_usage'));\n${SCHEMA}`);
  } catch (e) {
    await db.end();
    throw e;
  }
  return {
    /** 占住一次运行，直到连接关闭（进程被杀也会放开）。会话库同时只能由一个进程写，定时的 wake 可能撞上人手动开的。 */
    async claim(run: string) {
      const r = await db.query("select pg_try_advisory_lock(hashtext(current_schema()), hashtext($1)) as ok", [run]);
      if (!r.rows[0].ok) throw new Error(`运行 ${run} 正在别的进程里跑`);
    },
    async recorded(run: string): Promise<Set<string>> {
      const r = await db.query("select entry_id from llm_usage where source = 'harness' and run_id = $1", [run]);
      return new Set(r.rows.map((x) => x.entry_id));
    },
    async record(run: string, c: Charge) {
      await db.query(
        `insert into llm_usage (source, run_id, entry_id, model, prompt_tokens, output_tokens, cost_usd)
         values ('harness', $1, $2, $3, $4, $5, $6::numeric / 1000000) on conflict do nothing`,
        [run, c.entry, c.model, c.prompt, c.output, String(c.cost)],
      );
    },
    /** 这次运行花了多少、今天一共花了多少、今天的上限。 */
    async totals(run: string) {
      const r = await db.query(
        `select (select coalesce(sum(cost_usd), 0) from llm_usage where source = 'harness' and run_id = $1) as run,
                spent_usd, daily_usd from llm_today`, [run]);
      const row = r.rows[0];
      return { run: micros(row.run, "账本合计"), today: micros(row.spent_usd, "当天合计"), daily: micros(row.daily_usd, "每日预算 llm_budget.daily_usd ") };
    },
    close: () => db.end(),
  };
}
