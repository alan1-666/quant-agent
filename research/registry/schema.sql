-- 策略登记库。候选按源码的 sha256 去重，回测按「候选 + 参数」去重：同样的内容提交两次只有一条。

create table if not exists candidate (
    id bigint generated always as identity primary key,
    source_sha256 text not null unique,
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
    check ((status = 'rejected') = (reject_kind is not null))
);

create table if not exists backtest (
    id bigint generated always as identity primary key,
    candidate_id bigint not null references candidate,
    params jsonb not null,
    params_sha256 text not null,
    status text not null default 'queued' check (status in ('queued', 'running', 'done', 'failed')),
    result jsonb, -- result.json 的内容
    error text,
    created timestamptz not null default now(),
    finished timestamptz,
    unique (candidate_id, params_sha256),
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
