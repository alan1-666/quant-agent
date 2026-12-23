-- 数据库的两个账号（架构文档 §1）。用建表的那个管理员跑，可以反复跑；加了新表要再跑一次：
--     psql "$QUANT_DATABASE_URL" -f research/live/grants.sql
-- 密码不写在这里，建好以后用 \password research、\password trader 设。
do $$
declare
    role text;
begin
    foreach role in array array['research', 'trader'] loop
        if not exists (select from pg_roles where rolname = role) then
            execute format('create role %I login', role);
        end if;
        execute format('grant usage on schema %I to %I', current_schema(), role);
        execute format('revoke all on all tables in schema %I from %I', current_schema(), role);
    end loop;
    -- research：研究机上的程序，全部权限，包括建表（程序启动时会补建缺的表）。
    execute format('grant all on schema %I to research', current_schema());
    execute format('grant all on all tables in schema %I to research', current_schema());
    execute format('grant all on all sequences in schema %I to research', current_schema());
end $$;

-- trader：交易机。登记库只读，实盘结果只能追加：不能改、不能删，也不能读回来。
grant select on candidate, backtest, proposal, gate_result, lockbox_opening, stage_change, deployment, approval to trader;
grant insert on live_fill, live_equity, live_event to trader;
