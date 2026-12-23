-- 模型调用的共用账本：harness、OpenEvolve、写策略说明的脚本都往这里记，每日预算按它算。
-- 会话明细仍在 agent_entry；这里只管花了多少钱。

create table if not exists llm_usage (
    source text not null check (source in ('harness', 'openevolve', 'note')),
    run_id text not null,
    entry_id text not null, -- 同一次调用重复上报时去重用
    model text not null,
    prompt_tokens bigint not null default 0,
    output_tokens bigint not null default 0,
    cost_usd numeric(14, 6) not null, -- 不知道价格就不许记成 0，要报错
    created timestamptz not null default now(),
    primary key (source, run_id, entry_id)
);
create index if not exists llm_usage_created on llm_usage (created);

-- 每日预算只有一行，改它就是改上限。一天按 UTC 算。
create table if not exists llm_budget (
    only_row boolean primary key default true check (only_row),
    daily_usd numeric(14, 6) not null check (daily_usd >= 0)
);
insert into llm_budget (daily_usd) values (10) on conflict do nothing;

create or replace view llm_today as
select coalesce(sum(u.cost_usd), 0) as spent_usd,
       (select daily_usd from llm_budget) as daily_usd
from llm_usage u
where u.created >= date_trunc('day', now() at time zone 'utc') at time zone 'utc';
