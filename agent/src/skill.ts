// 技能：一个目录加一份 SKILL.md（Agent Skills 的公开格式）。
// 开头的 allowed-tools 就是这个技能的工具白名单，名单以外的工具不会注册，对模型不存在。
import { readFileSync } from "node:fs";
import { join } from "node:path";

export type Skill = { name: string; description: string; tools: string[]; body: string };

export function loadSkill(dir: string, name: string): Skill {
  if (!/^[a-z0-9-]+$/.test(name)) throw new Error(`技能名不合法：${name}`);
  const text = readFileSync(join(dir, name, "SKILL.md"), "utf8");
  const m = /^---\n([\s\S]*?)\n---\n([\s\S]*)$/.exec(text);
  if (!m) throw new Error(`${name}/SKILL.md 开头缺少 --- 包起来的说明`);
  const front: Record<string, string> = {};
  for (const line of m[1].split("\n")) {
    const at = line.indexOf(":");
    if (at > 0) front[line.slice(0, at).trim()] = line.slice(at + 1).trim();
  }
  const tools = (front["allowed-tools"] ?? "").split(/\s+/).filter(Boolean);
  if (front.name !== name || !front.description || tools.length === 0)
    throw new Error(`${name}/SKILL.md 要写 name（和目录同名）、description 和 allowed-tools`);
  return { name, description: front.description, tools, body: m[2].trim() };
}
