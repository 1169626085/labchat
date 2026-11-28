import { defineTool } from "@deepseek-ai/dsh-tools";
import { createUserMessage } from "@deepseek-ai/dsh-llm";
import { install } from "./adapter.mjs";
export const name = "labchat";
export const inject = ["tools", "agents", "sessions", "sessionPersistence"];
export function apply(ctx, config) {
  install(ctx, config, { defineTool, createUserMessage });
}
