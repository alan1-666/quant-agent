-- 策略登记库。同样的内容提交两次只有一条：候选按「源码 + 编译环境」去重，回测按「候选 + 参数 + 引擎和数据」去重。
-- 后面那一半变了就是新的一条，不会把旧结果当成新的返回。

create table if not exists candidate (
    id bigint generated always as identity primary key,
    source_sha256 text not null,
    toolchain_sha256 text not null, -- 策略工具包、外壳、依赖版本和源码检查规则
    source text not null,
    status text not null check (status in ('built', 'rejected')),
    reject_kind text check (reject_kind in ('source_check', 'compile', 'wasm_check')),
    reject_detail text,
    wasm bytea,
    wasm_sha256 text,
    -- 通过的最高一道门；只有编译通过的候选才有阶段。
    stage text check (stage in ('CANDIDATE', 'ROBUST', 'LOCKBOX', 'DEDUP', 'PAPER', 'LIVE_SMALL', 'LIVE', 'RETIRED')),
    origin jsonb not null default '{}', -- 谁写的：模型、提示词版本、token 数、费用
    build_ms integer not null,
    created timestamptz not null default now(),
    check ((status = 'built') = (wasm is not null and wasm_sha256 is not null and stage is not null)),
    check ((status = 'rejected') = (reject_kind is not null)),
    unique (source_sha256, toolchain_sha256)
);

create table if not exists backtest (
    id bigint generated always as identity primary key,
    candidate_id bigint not null references candidate,
    params jsonb not null,
    params_sha256 text not null,
    env_sha256 text not null, -- 回测程序、品种信息和行情数据
    status text not null default 'queued' check (status in ('queued', 'running', 'done', 'failed')),
    result jsonb, -- result.json 的内容
    error text,
    created timestamptz not null default now(),
    finished timestamptz,
    unique (candidate_id, params_sha256, env_sha256),
    check ((status = 'done') = (result is not null)),
    check ((status = 'failed') = (error is not null))
);

-- 提案：agent 请人看一个候选。一个候选只有一条，重复提交返回原来那条。批准不在这张表里（D15）。
create table if not exists proposal (
    id bigint generated always as identity primary key,
    candidate_id bigint not null unique references candidate,
    rationale text not null,
    created timestamptz not null default now()
);

-- 晋级门的结果。gate 1 打分，2 稳健性，3 锁箱，4 去重。env_sha256 是引擎、数据和门的规则的指纹。
-- 这两张表只给人看：MCP 服务没有读它们的工具，agent 看到锁箱结果就会照着调。
create table if not exists gate_result (
    candidate_id bigint not null references candidate,
    gate smallint not null check (gate between 1 and 4),
    env_sha256 text not null,
    passed boolean not null,
    detail jsonb not null,
    created timestamptz not null default now(),
    primary key (candidate_id, gate, env_sha256)
);

-- 锁箱对每份源码只开一次。引擎或数据变了也不重开，永远用第一次的结果。
create table if not exists lockbox_opening (
    source_sha256 text primary key,
    candidate_id bigint not null references candidate,
    result jsonb not null,
    opened timestamptz not null default now()
);
