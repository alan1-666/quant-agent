-- Polymarket 测量用的表。只增不改结构时可重复执行。
create table if not exists poly_market (
    id                   text primary key,
    condition_id         text,
    event_id             text,
    event_title          text,
    question             text,
    description          text,
    resolution_source    text,
    end_date             timestamptz,
    neg_risk             boolean not null,
    neg_risk_augmented   boolean not null,
    group_item_title     text,
    outcomes             jsonb,          -- ["Yes","No"]，和 tokens 一一对应
    tokens               jsonb,          -- 订单簿用的代币编号；拿不到时为 null，不轮询
    fee_rate             numeric,        -- 吃单费率；公式不是标准形式时为 null，算机会时排除
    volume_24h           numeric not null,
    accepting_orders     boolean not null,
    version              text,
    raw                  jsonb not null,
    first_seen           timestamptz not null default now(),
    last_seen            timestamptz not null      -- 最近一次在「未关闭」列表里看到它的时间
);
create index if not exists poly_market_event on poly_market (event_id);

-- 订单簿前几档。内容和上一轮相同就不写，所以一行的有效期到同一代币的下一行为止。
create table if not exists poly_book (
    token_id text not null,              -- 盘口的第一个代币；另一个的订单簿是它的镜像
    ts       timestamptz not null,       -- 这一轮开始的时间，同一轮的所有代币相同
    bids     jsonb not null,             -- [[价, 量], ...] 价从高到低
    asks     jsonb not null,             -- [[价, 量], ...] 价从低到高
    primary key (token_id, ts)
);

-- 每一轮采集留一行，用来查有没有中断。
create table if not exists poly_round (
    id        bigserial primary key,
    kind      text not null,             -- markets | books
    started   timestamptz not null,
    finished  timestamptz not null,
    n         integer not null,          -- 本轮处理的盘口数或代币数
    n_changed integer not null,
    error     text
);
create index if not exists poly_round_kind_started on poly_round (kind, started);
