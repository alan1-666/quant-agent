-- 数据库的两个账号（架构文档 §1）。用能建角色的管理员跑，研究机上是 postgres，不是建表的 quant。
-- 可以反复跑；加了新表要再跑一次。命令在 docs/notes/trade-host.md 第 3 步。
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
    -- 程序启动时会补建索引、换视图，这要求是表的属主。研究机上表都归普通账号 quant，让 research 以它的身份干活。
    -- 属主是超级用户时（本机、CI）不给：那等于把整个数据库交出去。
    select tableowner into strict role from pg_tables where schemaname = current_schema() and tablename = 'candidate';
    if not (select rolsuper from pg_roles where rolname = role) and role <> 'research' then
        execute format('grant %I to research', role);
        execute format('alter role research in database %I set role %I', current_database(), role);
    end if;
end $$;

-- trader：交易机。登记库只读，实盘结果只能追加：不能改、不能删，也不能读回来。
grant select on candidate, backtest, proposal, gate_result, lockbox_opening, stage_change, deployment, approval to trader;
grant insert on live_fill, live_equity, live_event to trader;
