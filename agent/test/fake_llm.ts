// 本地假模型：按脚本依次回复，OpenAI 兼容接口。脚本里的字符串是最终回答，[工具名, 参数] 是一次工具调用。
// 每次请求固定报 10 万输入、1000 输出 token，按 model.json 里的单价正好 0.525 美元。
import { appendFileSync, readFileSync } from "node:fs";
import { createServer } from "node:http";

export type Step = string | [string, Record<string, unknown>];

/** 脚本和请求记录都放在文件里，这样子进程被杀、重开之后，脚本接着往下走。 */
export async function startFakeLlm(script: Step[], logFile: string) {
  const requests = () => (readFileSync(logFile, "utf8").trim() || undefined)?.split("\n").map((l) => JSON.parse(l)) ?? [];
  appendFileSync(logFile, "");
  const server = createServer((req, res) => {
    let body = "";
    req.on("data", (d) => (body += d));
    req.on("end", () => {
      const n = requests().length;
      appendFileSync(logFile, JSON.stringify(JSON.parse(body)) + "\n");
      const step = script[Math.min(n, script.length - 1)];
      const delta = typeof step === "string"
        ? { role: "assistant", content: step }
        : { role: "assistant", tool_calls: [{ index: 0, id: `call${n + 1}`, type: "function", function: { name: step[0], arguments: JSON.stringify(step[1]) } }] };
      const base = { id: "x", object: "chat.completion.chunk", created: 1, model: "fake" };
      const usage = { prompt_tokens: 100_000, completion_tokens: 1000, total_tokens: 101_000 };
      res.writeHead(200, { "content-type": "text/event-stream" });
      res.write(`data: ${JSON.stringify({ ...base, choices: [{ index: 0, delta, finish_reason: null }] })}\n\n`);
      res.write(`data: ${JSON.stringify({ ...base, choices: [{ index: 0, delta: {}, finish_reason: typeof step === "string" ? "stop" : "tool_calls" }], usage })}\n\n`);
      res.end("data: [DONE]\n\n");
    });
  });
  await new Promise<void>((r) => server.listen(0, "127.0.0.1", r));
  const port = (server.address() as any).port;
  return {
    baseUrl: `http://127.0.0.1:${port}/v1`,
    requests,
    toolsSeen: () => requests().map((r: any) => (r.tools ?? []).map((t: any) => t.function.name).sort()),
    close: () => new Promise((r) => server.close(r)),
  };
}
