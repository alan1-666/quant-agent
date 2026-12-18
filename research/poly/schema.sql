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

-- 每一轮留一行，用来查有没有中断，也是「重建是对的」的证据。
-- markets：n = 盘口数。
-- feed：每 30 秒一行，n = 已同步的代币数，n_changed = 这段时间应用的增量条数。
-- recon：每分钟一行，n = 和 REST 快照比过的代币数，n_changed = 不一致的个数。
create table if not exists poly_round (
    id        bigserial primary key,
    kind      text not null,             -- markets | feed | recon
    started   timestamptz not null,
    finished  timestamptz not null,
    n         integer not null,
    n_changed integer not null,
    error     text
);
create index if not exists poly_round_kind_started on poly_round (kind, started);

-- 机会。一行是一次「从有利润到没利润」的过程。
create table if not exists poly_opp (
    id          bigserial primary key,
    key         text not null,          -- 组合标识，如 no:<事件编号>；同一个组合反复出现算同一个
    kind        text not null,          -- no_all | yes_all | pair
    event_id    text,
    n_legs      integer not null,
    payout      numeric not null,       -- 每份篮子保底收回多少
    opened      timestamptz not null,
    units       numeric not null,       -- 发现时能买多少份
    cost        numeric not null,       -- 含手续费
    profit      numeric not null,
    legs        jsonb not null,         -- 每条腿：代币、方向、限价、当时的前 5 档
    closed      timestamptz,
    close_reason text,                  -- gone（没利润了）| desync（订单簿失去同步）| removed
    peak_profit numeric,
    sim_at      timestamptz,            -- 模拟成交：发现后 5 秒按原计划的份数和限价去买
    sim_matched numeric,                -- 各条腿都买到的份数
    sim_profit  numeric,                -- 含多买的那部分再过 5 秒卖掉的盈亏
    sim_note    text                    -- full | partial | missed | legged（各腿买到的不一样多）| desync
);
create index if not exists poly_opp_opened on poly_opp (opened);
