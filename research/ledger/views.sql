-- 研究看板和告警读的视图，全部以 ops_ 开头。由 `python -m research.ops init` 在各张表建好之后执行，可以反复执行。
--
-- 只给人看。ops_candidate、ops_gate、ops_proposal 里有锁箱的结果（过没过门 3、停在哪一步），
-- MCP 服务和研究循环不许读这里的任何一个视图：模型看到锁箱结果就会照着调，锁箱就废了。
-- Grafana 用单独的只读账号，只能读文件末尾列出的那些：这些视图，加上 live_equity 和 ops_check 两张表。读不到源码和别的表。
--
-- 天和小时一律按 UTC 切，和每日预算一致。

-- 会话明细由 `agent export` 写入。结构照抄 agent/src/export.ts（tests/ops 核对两边一致），
-- 放在这里是因为看板那台机器上没有 agent，表也得先在。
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
);

-- 各台机器的定时自检（research/ops/__main__.py）写在这里，每项一行，只留最近一次。
-- 告警看两件事：ok 是不是假，at 是不是太旧（检查自己停了，或者整台机器没了）。
create table if not exists ops_check (
    name text primary key,
    ok boolean not null,
    detail text not null,
    at timestamptz not null default now()
);

drop view if exists ops_budget, ops_cost_day, ops_run, ops_agent_day, ops_candidate, ops_gate, ops_proposal, ops_demotion, ops_gate_latest;

-- 今天花了多少、占上限多少。上限是 0 或者没设，都按已经用完算。
create view ops_budget as
select spent_usd, daily_usd, case when daily_usd > 0 then spent_usd / daily_usd else 1 end as used
from llm_today;

-- 每天的费用以共用账本为准：harness、进化循环、写说明的脚本都记在里面。
create view ops_cost_day as
select date_trunc('day', created, 'UTC') as day, source, count(*) as calls,
       sum(prompt_tokens) as prompt_tokens, sum(output_tokens) as output_tokens, sum(cost_usd) as cost_usd
from llm_usage
group by 1, 2;

-- 每次 agent 运行一行。一步 = 一次模型调用。
create view ops_run as
select run_id, min(skill) as skill, min(at) as started, max(at) as ended,
       count(model) as steps, count(tool) as tool_calls, count(*) filter (where is_error) as tool_errors,
       count(*) filter (where is_error)::numeric / nullif(count(tool), 0) as tool_error_rate,
       -- 有一步不知道费用，整次就显示空，不显示一个偏小的数
       case when bool_or(model is not null and cost is null) then null else coalesce(sum(cost), 0) end as cost_usd
from agent_entry
group by run_id;

create view ops_agent_day as
select date_trunc('day', at, 'UTC') as day, count(distinct run_id) as runs, count(model) as steps,
       count(tool) as tool_calls, count(*) filter (where is_error) as tool_errors,
       count(*) filter (where is_error)::numeric / nullif(count(tool), 0) as tool_error_rate
from agent_entry
where at is not null
group by 1;

-- 每个候选现在还算数的门结果。
-- 1. 换了引擎或数据会重过一遍门 1 到 4，只看最近那一套环境，不把新旧混在一起。
--    门 5 要在模拟盘跑满十几天才判，那时数据早更新过、环境已经不同，所以单独取最近一次。
-- 2. 前面的门没过，后面的就作废：重跑时停在第一道没过的门，后面各道上次的行还留在表里。
create view ops_gate_latest as
with env as (
    select distinct on (candidate_id) candidate_id, env_sha256
    from gate_result where gate < 5 order by candidate_id, created desc, gate desc
), latest as (
    select g.candidate_id, g.gate, g.passed, g.detail from gate_result g join env using (candidate_id, env_sha256) where g.gate < 5
    union all
    (select distinct on (candidate_id) candidate_id, gate, passed, detail
     from gate_result where gate = 5 order by candidate_id, created desc)
)
select candidate_id, gate, passed, detail
from latest l
where not exists (select from latest p where p.candidate_id = l.candidate_id and p.gate < l.gate and not p.passed);

-- 每个候选一行，failure 是它停在哪里；空表示都过了，或者还没过门。
create view ops_candidate as
select c.id, c.created, c.status, c.stage, c.origin ->> 'model' as model, c.build_ms,
       case
           when c.reject_kind = 'source_check' then '源码检查'
           when c.reject_kind = 'compile' then '编译错'
           when c.reject_kind = 'wasm_check' then '模块检查'
           -- 没跑过晋级门的，先看进化循环自己打的分，再看它自己的回测任务
           when e.failure = 'fuel' then 'fuel 用完'
           when e.failure = 'trap' then '运行出错'
           when e.failure = 'timeout' then '超时'
           when e.failure = 'no_score' then '分数低' -- 成交太少之类，算不出分。门 1 也这么归
           when f.gate = 1 and not f.detail ? 'score' or f.gate is null and b.error is not null then
               -- 门 1 没有分数，说明回测没跑完。wasmtime 的原话是 all fuel consumed
               case when coalesce(f.detail ->> 'failures', b.error) like '%all fuel consumed%' then 'fuel 用完' else '运行出错' end
           when f.gate = 1 then '分数低'
           when f.gate = 2 then '不稳健'
           when f.gate = 3 then '锁箱'
           when f.gate = 4 then '重复'
           when f.gate = 5 then '模拟盘'
       end as failure
from candidate c
left join lateral (select gate, detail from ops_gate_latest g
                   where g.candidate_id = c.id and not g.passed order by gate limit 1) f on true
left join lateral (select error from backtest t
                   where t.candidate_id = c.id and t.status = 'failed'
                     and not exists (select from gate_result g where g.candidate_id = c.id)
                   order by t.id desc limit 1) b on true
left join lateral (select failure from evolve_eval v
                   where v.candidate_id = c.id
                     and not exists (select from gate_result g where g.candidate_id = c.id)
                   order by v.created desc limit 1) e on true;

-- 每道门：试了几个、过了几个、平均花多少钱过一个。
-- 平均成本 = 账本里的全部费用 ÷ 账本开始记账之后提交、并且过了这道门的候选数。没有一个过，就是空。
create view ops_gate as
select n.gate, n.name, count(g.candidate_id) as tried, count(*) filter (where g.passed) as passed,
       count(*) filter (where g.passed)::numeric / nullif(count(g.candidate_id), 0) as pass_rate,
       t.cost_usd / nullif(count(*) filter (where g.passed and c.created >= t.since), 0) as cost_per_pass_usd
from (values (1, '打分'), (2, '稳健性'), (3, '锁箱'), (4, '去重'), (5, '模拟盘')) n (gate, name)
left join ops_gate_latest g using (gate)
left join candidate c on c.id = g.candidate_id
cross join (select min(created) as since, sum(cost_usd) as cost_usd from llm_usage) t
group by n.gate, n.name, t.cost_usd;

create view ops_proposal as
select p.id, p.created, p.candidate_id, c.stage, (g.detail ->> 'score')::numeric as score, p.rationale
from proposal p
join candidate c on c.id = p.candidate_id
left join ops_gate_latest g on g.candidate_id = p.candidate_id and g.gate = 1;

-- 从实盘降回模拟盘的，每个候选只留最近一次。告警读它。
create view ops_demotion as
select distinct on (s.candidate_id) s.created, s.candidate_id, d.strategy_id, s.from_stage, s.who, s.why
from stage_change s
left join deployment d using (candidate_id)
where s.from_stage in ('LIVE_SMALL', 'LIVE') and s.to_stage = 'PAPER'
order by s.candidate_id, s.id desc;

do $$
begin
    if exists (select from pg_roles where rolname = 'grafana') then
        execute format('grant usage on schema %I to grafana', current_schema());
        grant select on live_equity, ops_check, ops_budget, ops_cost_day, ops_run, ops_agent_day, ops_candidate, ops_gate, ops_proposal, ops_demotion to grafana;
    end if;
end $$;
