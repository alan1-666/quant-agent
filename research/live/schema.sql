-- 模拟盘和实盘的结果。trader 把每件事追加到本机的 jsonl 文件，再由 research/live/ship.py 灌进来，
-- 重复灌不会重复计。交易进程自己不连数据库：数据库慢、断、满都影响不到交易。

create table if not exists live_fill (
    account_id integer not null,
    seq bigint not null, -- trader 写 jsonl 时的行号，按账户递增
    boot bigint not null, -- 进程启动时刻（纳秒），重启后 seq 从头开始
    mode text not null check (mode in ('paper', 'live')),
    strategy_id integer not null,
    instrument_id integer not null,
    ts_ns bigint not null,
    cl_id numeric(20) not null,
    side smallint not null check (side in (1, -1)),
    is_maker boolean not null,
    price bigint not null, -- raw
    qty bigint not null,   -- raw
    fee bigint not null,   -- 10^-8
    primary key (account_id, boot, seq)
);

-- 每分钟一条权益。
create table if not exists live_equity (
    account_id integer not null,
    ts_ns bigint not null,
    mode text not null check (mode in ('paper', 'live')),
    strategy_id integer not null,
    equity bigint not null, -- 10^-8
    fees bigint not null,
    funding bigint not null,
    primary key (account_id, ts_ns)
);

-- 熔断、对账差异、策略出错、重启这类事件。
create table if not exists live_event (
    boot bigint not null,
    seq bigint not null,
    ts_ns bigint not null,
    kind text not null,
    scope text not null,
    detail jsonb not null default '{}',
    primary key (boot, seq)
);
