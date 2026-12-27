# FLUX.3 Image Klein 本地绘图插件 (`memestudio.flux3-klein`)

本插件以原生 C++20 直接托管 `stable-diffusion.cpp` 的 `sd-server.exe` 进程，为 `MemeStudio` 提供基于 **FLUX.3 Image Klein**（5.6B 蒸馏版）与 **FLUX.3 Image Klein Base** 的本地离线文生图与原生多参考图编辑（最多 10 张参考图）能力，无需 Python 运行时。

## 所需模型组件

根据 [stable-diffusion.cpp FLUX.3 官方文档](https://github.com/leejet/stable-diffusion.cpp/blob/master/docs/models/flux3.md)，FLUX.3 Image Klein 仅需以下 3 个组件（参考图编辑无需额外 `mmproj`）：

1. **扩散模型 (`--diffusion-model`)**：`FLUX.3 Image Klein`（蒸馏 16 步版，GGUF 或 Safetensors）或 `FLUX.3 Image Klein Base`。
2. **FLUX.2 VAE (`--vae`)**：`flux2_ae.safetensors` 或 FLUX.3 配套 `ae.safetensors`。
3. **文本编码器 (`--llm`)**：`Qwen3-VL-4B-Instruct`（GGUF 如 `Qwen3-VL-4B-Instruct-Q4_K_M.gguf` 或 Safetensors）。

## 采样参数与参考图编辑说明

- **Klein 蒸馏 / Base 双预设**：默认启用 **Klein 16步蒸馏预设**（`euler`、`steps = 16`、`CFG = 1.0`）；取消勾选切换为 Klein Base 自定义模式（默认 `steps = 20`、`CFG = 3.5`）。
- **原生多参考图编辑**：上传 1~10 张参考图（单图修图、角色替换、首页多图合成）自动通过 `ref_images` 数组送入模型，无需外部 `mmproj`。
- **分辨率对齐**：FLUX.2 VAE 要求宽高为 `16` 的整数倍（`128..2048`，默认 `1024x1024`）。

## 架构与数据隔离保证

- **零安装目录写入**：所有配置文件（`flux3-klein-config.json`）与运行日志（`sd-server.log`）统一存放在 `%LOCALAPPDATA%\MemeStudio\plugins\memestudio.flux3-klein\`。
- **冷启动防死端口**：`session_takeover` 落盘时恒写为 `false`，杜绝冷启动或异常退出残留不可达端点。

## LoRA 挂载支持

- 支持在面板 **「LoRA 挂载 (可选)」** 中直接添加一个或多个 `.safetensors` LoRA 文件（格式 `路径:权重`，多条以分号 `;` 分隔，例如 `D:\loras\style.safetensors:0.8; D:\loras\edit.safetensors:1.0`），或在 `configure` JSON 中传入结构化 `loras` 数组与可选 `lora_dir`。
- 启动 `sd-server.exe` 时自动推导公共 `--lora-model-dir`，并在 `/sdcpp/v1/img_gen` 请求中按 `stable-diffusion.cpp` 官方规范发送结构化相对路径 `lora` 数组（避免服务端忽略 prompt 内的 `<lora:...>` 标签）。
