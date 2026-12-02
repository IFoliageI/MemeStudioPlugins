# 通用 MCP 调用插件 (`memestudio.universal-mcp`)

本插件内置原生 C++20 **Model Context Protocol (MCP)** JSON-RPC 2.0 本地服务端（`127.0.0.1` Streamable HTTP）及零外部依赖 `stdio` 桥接脚本，支持任意兼容 MCP 的 AI Agent（如 Claude Desktop、Claude Code、Cursor、Windsurf、Cline、VS Code Copilot、DeepSeek Harness 等）安全调用 MemeStudio 基础能力。

## 核心能力

- **标准 MCP 协议支持**（JSON-RPC 2.0，`2025-03-26` / `2024-11-05`）：
  - 完整实现 `initialize`、`notifications/initialized`、`ping`、`tools/list`、`tools/call`。
  - 暴露 6 个带完整 JSON Schema 的标准工具：`memestudio_status`、`memestudio_inspect`、`memestudio_models`、`memestudio_replace`、`memestudio_draw`、`memestudio_retouch`。
- **HTTP & Stdio 双传输开箱即用**：
  - **Streamable HTTP**：`POST http://127.0.0.1:<port>/mcp`（默认端口 `18288`，支持 Bearer Token 鉴权）。
  - **Stdio 桥接**：随附 `resources/mcp-stdio-bridge.mjs`（Node.js 18+ 零依赖），自动读取 `%LOCALAPPDATA%\MemeStudio\plugins\memestudio.universal-mcp\mcp-runtime.json` 中的端口与令牌，直接适配仅支持 `stdio` 的 MCP 宿主。
- **一键复制客户端配置 & 自动刷新日志**：
  - 在配置面板中可一键复制 HTTP 或 Stdio 模式的 `mcpServers` JSON 配置，并支持实时查看调用日志与「自动刷新日志」开关。

## 使用说明

1. 将 `plugins/universal-mcp/` 放入 `MemeStudio.exe` 同级的 `plugins/` 目录并在 **插件管理** 中启用。
2. 点击顶部扩展栏 **通用 MCP…**，按需勾选允许调用的工具、端口及每日配额上限。
3. 点击 **复制 HTTP 配置** 或 **复制 Stdio 配置**，粘贴到目标 Agent 的 MCP 配置文件即可接入。
