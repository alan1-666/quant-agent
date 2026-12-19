import { spawn } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { startFakeLlm, type Step } from "./fake_llm.ts";

const HERE = import.meta.dirname;
const REPO = resolve(HERE, "../..");

/** 一套隔离的环境：临时目录、假模型、假 MCP 服务。cli() 起真的命令行子进程。 */
export async function sandbox(t: { after(fn: () => unknown): void }, script: Step[], extraEnv: Record<string, string> = {}) {
  const dir = mkdtempSync(join(tmpdir(), "agent-test-"));
  const llm = await startFakeLlm(script, join(dir, "llm.log"));
  t.after(() => llm.close()); // 断言失败时也要关掉，否则测试进程退不出来
  // 单价按每百万 token 计：10 万输入 + 1000 输出 = 0.5 + 0.025 = 0.525 美元一次请求
  writeFileSync(join(dir, "model.json"), JSON.stringify({
    provider: "fake", id: "fake", baseUrl: llm.baseUrl, apiKeyEnv: "FAKE_KEY",
    cost: { input: 5, output: 25, cacheRead: 0, cacheWrite: 0 }, contextWindow: 1_000_000, maxTokens: 8000,
  }));
  const env = {
    ...process.env, NODE_NO_WARNINGS: "1", FAKE_MCP_DIR: dir,
    AGENT_RUNS_DIR: join(dir, "runs"), AGENT_MODEL_FILE: join(dir, "model.json"), AGENT_SKILLS_DIR: join(HERE, "skills"),
    AGENT_MCP_COMMAND: JSON.stringify(["uv", "run", "--project", REPO, "python", join(HERE, "fake_mcp.py")]),
    ...extraEnv,
  };
  const start = (...args: string[]) => {
    const child = spawn("node", [join(HERE, "../src/cli.ts"), ...args], { env });
    let out = "";
    child.stdout.on("data", (d) => (out += d));
    child.stderr.on("data", (d) => (out += d));
    const done = new Promise<{ code: number | null; out: string }>((r) => child.on("close", (code) => r({ code, out })));
    return { child, done };
  };
  const read = (name: string) => (existsSync(join(dir, name)) ? readFileSync(join(dir, name), "utf8") : "");
  return {
    dir, llm, env, start,
    cli: (...args: string[]) => start(...args).done,
    calls: () => read("calls.log").split("\n").filter(Boolean),
    store: () => JSON.parse(read("store.json") || "[]") as string[],
  };
}

export async function until(check: () => boolean, ms = 20_000) {
  for (const end = Date.now() + ms; Date.now() < end;) {
    if (check()) return;
    await new Promise((r) => setTimeout(r, 50));
  }
  throw new Error("等超时了");
}
