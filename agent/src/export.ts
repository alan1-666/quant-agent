// 把一次运行的会话记录导入 Postgres，给研究看板用：每次模型调用的 token 和费用、每次工具调用的耗时和成败。
// 按（运行编号，条目编号）去重，同一次运行导多少遍都一样，所以可以放心定时导。
import pg from "pg";
import { cx, type Run } from "./agent.ts";

const SCHEMA = `
create table if not exists agent_entry (
    run_id text not null,
    entry_id bigint not null,
    kind text not null,
    at timestamptz,
    skill text not null,
    model text,
    tool text,
    is_error boolean,
    input_tokens bigint,
    output_tokens bigint,
    cost numeric,
    duration_ms integer,
    primary key (run_id, entry_id)
)`;

export async function exportRun(run: Run): Promise<number> {
  const url = process.env.QUANT_DATABASE_URL;
  if (!url) throw new Error("要设置 QUANT_DATABASE_URL");
  const client = new pg.Client({ connectionString: url });
  await client.connect();
  try {
    await client.query(SCHEMA);
    let inserted = 0;
    for (let cursor: any; ;) {
      const page: any = await run.root.entries({}, 200, cursor, cx);
      for (const entry of page.items) {
        const m: any = entry.model?.[0] ?? {};
        const r = await client.query(
          `insert into agent_entry (run_id, entry_id, kind, at, skill, model, tool, is_error, input_tokens, output_tokens, cost, duration_ms)
           values ($1, $2, $3, to_timestamp($4::double precision / 1000), $5, $6, $7, $8, $9, $10, $11, $12)
           on conflict (run_id, entry_id) do nothing`,
          [run.id, entry.id, entry.kind, m.timestamp ?? null, run.skill.name, m.model ? `${m.provider}/${m.model}` : null,
            m.toolName ?? null, m.isError ?? null, m.usage?.input ?? null, m.usage?.output ?? null, m.usage?.cost?.total ?? null,
            m.durationMs ?? null],
        );
        inserted += r.rowCount ?? 0;
      }
      cursor = page.next;
      if (cursor === undefined || page.items.length === 0) break;
    }
    return inserted;
  } finally {
    await client.end();
  }
}
