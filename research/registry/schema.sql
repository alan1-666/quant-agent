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

-- 晋级门的结果。gate 1 打分，2 稳健性，3 锁箱，4 去重，5 模拟盘。env_sha256 是引擎、数据和门的规则的指纹。
-- 这两张表只给人看：MCP 服务没有读它们的工具，agent 看到锁箱结果就会照着调。
create table if not exists gate_result (
    candidate_id bigint not null references candidate,
    gate smallint not null check (gate between 1 and 5),
    env_sha256 text not null,
    passed boolean not null,
    detail jsonb not null,
    created timestamptz not null default now(),
    primary key (candidate_id, gate, env_sha256)
);

-- 锁箱对每个策略只开一次。引擎或数据变了也不重开，永远用第一次的结果。
-- 换了源码、训练段的表现却几乎一样的，算同一个策略：另记一行，candidate_id 和 result 写第一次开的那个候选的。
create table if not exists lockbox_opening (
    source_sha256 text primary key,
    candidate_id bigint not null references candidate,
    result jsonb not null,
    daily float8[] not null, -- 这份源码在训练段每天的盈亏 ÷ 初始资金，以后的候选拿自己的来比，认是不是同一个策略
    end_ns bigint not null,  -- daily 的最后一天结束的时刻
    opened timestamptz not null default now()
);

-- 这两列是后加的，当时还没有开过锁箱。老库里要是已经有行，这里会报错停下：先把那几个候选的训练段重跑一遍，补上再来。
do $$ begin
    if not exists (select from pg_attribute where attrelid = 'lockbox_opening'::regclass and attname = 'daily') then
        alter table lockbox_opening add column daily float8[] not null, add column end_ns bigint not null;
    end if;
end $$;

-- 门 5 是后加的，老库里的约束只放行到 4。只在需要时改，免得每次启动都锁表。
do $$ begin
    if exists (select from pg_constraint where conrelid = 'gate_result'::regclass
               and conname = 'gate_result_gate_check' and pg_get_constraintdef(oid) not like '%5%') then
        alter table gate_result drop constraint gate_result_gate_check;
        alter table gate_result add constraint gate_result_gate_check check (gate between 1 and 5);
    end if;
end $$;

-- 阶段变更的历史：谁、为什么、什么时候。只追加。规则在 store.py 的 AUTO 和 HUMAN。
create table if not exists stage_change (
    id bigint generated always as identity primary key,
    candidate_id bigint not null references candidate,
    from_stage text not null,
    to_stage text not null,
    who text not null,
    why text not null,
    created timestamptz not null default now()
);

-- 候选在交易机上怎么跑模拟盘。进实盘以后用的账户和资金在签名里，不在这里；降级回来接着用这一行。
create table if not exists deployment (
    strategy_id integer generated always as identity primary key, -- 交易机上的策略号
    candidate_id bigint not null unique references candidate,
    paper_account_id integer unique check (paper_account_id > 0), -- 一个账户只给一个策略；下线后置空，让出来
    capital bigint not null check (capital > 0),                  -- 10^-8
    leverage_bp bigint not null check (leverage_bp > 0),          -- 万分之一，10000 = 1 倍
    instruments jsonb not null,                                   -- 品种编号的数组
    created timestamptz not null default now()
);

-- 人的批准（D15）。这里只是存放：交易机不信这张表，只信签名。
create table if not exists approval (
    id bigint generated always as identity primary key,
    candidate_id bigint not null references candidate,
    stage text not null check (stage in ('LIVE_SMALL', 'LIVE')),
    payload text not null, -- 被签的原始字节（ASCII 的 JSON）
    signature text not null,
    key_id text not null,
    created timestamptz not null default now()
);

-- 公司行动：正股什么时候分红、拆股。只追加：金额变了就加一个版本，回测要知道当时能看到的是哪个数。
-- 某一刻能看到的，是 known_at 已到的里面版本号最大的。
-- 填表和核对在 research/events/actions.py。
create table if not exists corp_action (
    figi text not null,
    kind text not null check (kind in ('cash_dividend', 'split')),
    ex_date date not null,           -- 除息日、除权日，正股当地的日期。同一天有两笔分红的合成一笔
    version smallint not null check (version > 0),
    amount numeric check (amount > 0), -- 每股，税前
    currency text,
    shares_new integer check (shares_new > 0), -- 1 拆 8 是 8 和 1，8 合 1 是 1 和 8
    shares_old integer check (shares_old > 0),
    estimated boolean not null,
    known_at timestamptz not null,   -- 这一版最早什么时候能查到，回测里策略在这之前看不到它
    status text not null check (status in ('unverified', 'verified')),
    source text not null,
    created timestamptz not null default now(),
    primary key (figi, kind, ex_date, version),
    check (case kind
        when 'split' then num_nonnulls(shares_new, shares_old) = 2 and shares_new <> shares_old and num_nonnulls(amount, currency) = 0
        else num_nonnulls(amount, currency) = 2 and num_nonnulls(shares_new, shares_old) = 0 end)
);

-- 每家怎么处理：一件事、一个合约一行，当时合约已经上线才有。按 config/venue_rules.json 生成，
-- config/corp_actions.json 里写了的盖过去，actual_* 从交易所的结算记录来。每次填表整张重算。
create table if not exists venue_action (
    figi text not null,
    kind text not null,
    ex_date date not null,
    v1 smallint generated always as (1) stored, -- 只为了能指向 corp_action：每件事都有第 1 版
    venue text not null,
    symbol text not null,
    treatment text not null check (treatment in ('special_funding', 'contract_adjust', 'settle_close', 'none')),
    reduce_only_at timestamptz,        -- 从这时起只许减仓
    effective_at timestamptz not null, -- 分红：从这时起价格不含这笔分红，要结算的也在这时结。拆股：停盘
    resume_at timestamptz,             -- 恢复交易
    source text not null,
    fx numeric check (fx > 0),         -- 合约的一个计价单位合多少分红的货币。拆股没有
    actual_at timestamptz,
    actual_amount numeric,             -- 多头每张合约实际收到多少，按合约的计价单位
    note text,
    primary key (figi, kind, ex_date, venue, symbol),
    foreign key (figi, kind, ex_date, v1) references corp_action,
    check ((actual_at is null) = (actual_amount is null)),
    check ((fx is null) = (kind = 'split'))
);
