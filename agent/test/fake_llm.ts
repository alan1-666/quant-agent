// 本地假模型：按脚本依次回复。脚本里的字符串是最终回答，[工具名, 参数] 是一次工具调用。
// OpenAI 兼容接口：每次请求固定报 10 万输入、1000 输出 token，按 model.json 里的单价正好 0.525 美元。
// /v1/messages 是 Anthropic 格式：第一次报 2000 token 写缓存，之后报 2000 读缓存、300 写缓存；另有 7 个普通输入、50 输出。
import { appendFileSync, readFileSync } from "node:fs";
import { createServer, type ServerResponse } from "node:http";

export type Step = string | [string, Record<string, unknown>];

type Options = {
  hold?: number; // 攒够这么多个请求才一起回复，用来造「同时在途」
  usage?: boolean; // false：不报用量
};

/** 脚本和请求记录都放在文件里，这样子进程被杀、重开之后，脚本接着往下走。 */
export async function startFakeLlm(script: Step[], logFile: string, { hold = 1, usage: reportsUsage = true }: Options = {}) {
  const requests = () => (readFileSync(logFile, "utf8").trim() || undefined)?.split("\n").map((l) => JSON.parse(l)) ?? [];
  appendFileSync(logFile, "");
  let held: (() => void)[] = [];
  const server = createServer((req, res) => {
    let body = "";
    req.on("data", (d) => (body += d));
    req.on("end", () => {
      const n = requests().length;
      appendFileSync(logFile, JSON.stringify({ ...JSON.parse(body), _key: req.headers["x-api-key"] }) + "\n");
      const step = script[Math.min(n, script.length - 1)];
      held.push(() => (req.url!.startsWith("/v1/messages") ? anthropic : openai)(res, step, n));
      if (n + 1 < hold) return;
      for (const reply of held) reply();
      held = [];
    });
  });

  function openai(res: ServerResponse, step: Step, n: number) {
    const delta = typeof step === "string"
      ? { role: "assistant", content: step }
      : { role: "assistant", tool_calls: [{ index: 0, id: `call${n + 1}`, type: "function", function: { name: step[0], arguments: JSON.stringify(step[1]) } }] };
    const base = { id: "x", object: "chat.completion.chunk", created: 1, model: "fake" };
    const usage = { prompt_tokens: 100_000, completion_tokens: 1000, total_tokens: 101_000 };
    res.writeHead(200, { "content-type": "text/event-stream" });
    res.write(`data: ${JSON.stringify({ ...base, choices: [{ index: 0, delta, finish_reason: null }] })}\n\n`);
    res.write(`data: ${JSON.stringify({ ...base, choices: [{ index: 0, delta: {}, finish_reason: typeof step === "string" ? "stop" : "tool_calls" }], ...(reportsUsage && { usage }) })}\n\n`);
    res.end("data: [DONE]\n\n");
  }
  await new Promise<void>((r) => server.listen(0, "127.0.0.1", r));
  const port = (server.address() as any).port;
  return {
    url: `http://127.0.0.1:${port}`,
    requests,
    toolsSeen: () => requests().map((r: any) => (r.tools ?? []).map((t: any) => t.function.name).sort()),
    close: () => new Promise((r) => server.close(r)),
  };
}

// 事件的顺序和字段照 https://platform.claude.com/docs/en/build-with-claude/streaming 。
function anthropic(res: ServerResponse, step: Step, n: number) {
  const send = (e: any) => res.write(`event: ${e.type}\ndata: ${JSON.stringify(e)}\n\n`);
  const usage = { input_tokens: 7, output_tokens: 1, cache_read_input_tokens: n ? 2000 : 0, cache_creation_input_tokens: n ? 300 : 2000 };
  const text = typeof step === "string";
  res.writeHead(200, { "content-type": "text/event-stream" });
  send({ type: "message_start", message: { id: `msg_${n}`, type: "message", role: "assistant", content: [], model: "claude-opus-5-6", stop_reason: null, stop_sequence: null, usage } });
  send({ type: "content_block_start", index: 0, content_block: text ? { type: "text", text: "" } : { type: "tool_use", id: `toolu_${n}`, name: step[0], input: {} } });
  send({ type: "content_block_delta", index: 0, delta: text ? { type: "text_delta", text: step } : { type: "input_json_delta", partial_json: JSON.stringify(step[1]) } });
  send({ type: "content_block_stop", index: 0 });
  send({ type: "message_delta", delta: { stop_reason: text ? "end_turn" : "tool_use", stop_sequence: null }, usage: { ...usage, output_tokens: 50 } });
  send({ type: "message_stop" });
  res.end();
}
