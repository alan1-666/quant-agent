-- 进化循环自己的表。候选仍在 candidate，费用仍在 llm_usage，这里只放那两张表装不下的。

-- 一次搜索一行。看板看它知道循环是在跑、因为预算暂停中，还是已经停了。
create table if not exists evolve_run (
    run_id text primary key,
    -- waiting_upstream：模型接口限流或出错，在退避重试
    state text not null check (state in ('running', 'paused_budget', 'waiting_upstream', 'finished', 'stopped', 'failed')),
    reason text not null default '',
    state_since timestamptz not null default now(),
    heartbeat timestamptz not null default now(), -- 每 10 秒更新；停了很久而状态还是 running，说明进程被强杀了
    iteration integer not null default 0, -- 做完了几次。没轮到、做到一半的不算
    iterations integer not null,
    prompt_version text not null,
    env_sha256 text not null, -- 引擎、数据、规则和编译环境。变了的话旧种群的分数和新的不能比
    config jsonb not null,
    started timestamptz not null default now()
);

-- 每个候选在循环里的得分。同样的引擎、数据和规则下只算一次。
create table if not exists evolve_eval (
    candidate_id bigint not null references candidate,
    env_sha256 text not null,
    score double precision not null, -- 0 到 1，给循环用
    raw double precision, -- 单位是夏普，给人看；没算出来是空
    failure text check (failure in ('source_check', 'compile', 'wasm_check', 'trap', 'fuel', 'timeout', 'no_score')),
    reason text not null default '', -- 报错原文
    detail jsonb not null default '{}',
    ms integer not null,
    created timestamptz not null default now(),
    primary key (candidate_id, env_sha256),
    check (failure is null or score = 0)
);

-- 已经发出去、还没入账的模型调用。发之前先落这一条，入账时删掉。
-- 进程被强杀、断电、等不到回复的，会剩在这里：钱可能已经花了但不知道多少，按 max_usd 入账，宁可多记。
create table if not exists evolve_llm_call (
    source text not null,
    run_id text not null,
    entry_id text not null,
    model text not null,
    max_prompt_tokens bigint not null,
    max_output_tokens bigint not null,
    max_usd numeric(14, 6) not null,
    created timestamptz not null default now(),
    primary key (source, run_id, entry_id)
);

-- 策略说明：过了门 4 的候选各一页，人工批准时看。
create table if not exists strategy_note (
    candidate_id bigint primary key references candidate,
    model text not null,
    prompt_version text not null,
    text text not null,
    created timestamptz not null default now()
);
