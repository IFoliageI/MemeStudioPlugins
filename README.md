# 通用 Skill 调用插件 (`memestudio.universal-skill`)

本插件为所有支持 **Agent Skills 开放规范 (`SKILL.md`)** 的 AI Agent（如 Claude Code、Codex、OpenCode、Cursor、DeepSeek Harness 等）提供标准化、受权限与日配额管控的 MemeStudio 通用能力调用接口。

## 核心能力

- **同账户安全命名管道**：仅面向当前登录 Windows 用户 SID 开放 `\\.\pipe\MemeStudio.UniversalSkill.v1`，绝不暴露已保存的商业 API 密钥。
- **6 项基础通用操作**：
  - `status`：查询服务状态、权限策略与今日配额
  - `inspect`：零像素探测图片/GIF 元数据
  - `models`：获取当前可用图像模型列表
  - `replace`：角色替换（单图或动图 GIF）
  - `draw`：提示词文生图
  - `retouch`：提示词整图修图 / 局部区域精修
- **一键导出标准 Skill 包**：内含符合规范的 `SKILL.md`、零依赖 Node.js 调用脚本 `scripts/memestudio-skill.mjs` 及参数参考 `references/api.md`，可在面板点击 **导出 Skill 目录…** 直接安装到任意 Agent 的 Skills 目录。
- **调用审计日志与自动刷新**：支持在面板实时查看调用记录并可选开启「自动刷新日志」。

## 使用说明

1. 将 `plugins/universal-skill/` 放入 `MemeStudio.exe` 同级的 `plugins/` 目录并在 **插件管理** 中启用。
2. 点击顶部扩展栏 **通用 Skill…**，按需勾选允许外部 Agent 调用的操作与日配额上限。
3. 点击 **导出 Skill 目录…**，选择目标 Agent 的 Skills 文件夹（如 `~/.claude/skills/memestudio` 或项目 `.skills/memestudio`）。
4. 外部 Agent 即可通过 `node scripts/memestudio-skill.mjs <operation> '<json_args>'` 安全调用 MemeStudio 各项基础能力。
