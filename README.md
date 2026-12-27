# MOSS-Image-SFT 本地绘图插件 (`memestudio.moss-image-sft`)

本插件以原生 C++20 直接托管 `stable-diffusion.cpp` 的 `sd-server.exe` 进程，为 `MemeStudio` 提供基于 **MOSS-Image-SFT**（5B DiT，中英文文字渲染与复杂排版友好）的本地离线文生图、图生图与参考图编辑能力，无需 Python 运行时。

## 所需模型组件

根据 [stable-diffusion.cpp MOSS-Image 官方文档](https://github.com/leejet/stable-diffusion.cpp/blob/master/docs/models/moss_image.md)，MOSS-Image-SFT 需要以下组件：

1. **扩散模型 (`--diffusion-model`)**：`MOSS-Image-SFT` 权重（GGUF 如 `moss_image_sft-Q4_K_M.gguf` / INT8 ConvRot / Safetensors）。
2. **FLUX.2 VAE (`--vae`)**：`flux2_ae.safetensors`（或配套 `ae.safetensors`）。
3. **文本编码器 (`--llm`)**：`Qwen3.5-9B`（GGUF 如 `Qwen3.5-9B-Q4_K_M.gguf`）。
4. **外部分词器 (`--tokenizer`，必选)**：`tokenizer.json` / `tokenizer_qwen3.5.json`（Qwen3.5 词表与内置 Qwen 词表不同，启动时必须传入）。
5. **视觉投影 (`--llm_vision`，可选)**：`Qwen3.5-9B` 的 `mmproj-BF16.gguf`，用于视觉参考图输入与编辑工作流。

## 推荐默认参数

- **采样器 / 步数 / CFG / Flow Shift**：官方配方默认 `euler`、`steps = 20`、`CFG = 3.0`、`flow_shift = 5.0`。
- **分辨率对齐**：FLUX.2 VAE 要求宽高为 `16` 的整数倍（`128..2048`，默认 `1024x1024`）。

## 架构与数据隔离保证

- **零安装目录写入**：所有配置文件（`moss-image-sft-config.json`）与运行日志（`sd-server.log`）统一存放在 `%LOCALAPPDATA%\MemeStudio\plugins\memestudio.moss-image-sft\`。
- **冷启动防死端口**：`session_takeover` 落盘时恒写为 `false`，杜绝冷启动或异常退出残留不可达端点。

## LoRA 挂载支持

- 支持在面板 **「LoRA 挂载 (可选)」** 中直接添加一个或多个 `.safetensors` LoRA 文件（格式 `路径:权重`，多条以分号 `;` 分隔，例如 `D:\loras\style.safetensors:0.8; D:\loras\edit.safetensors:1.0`），或在 `configure` JSON 中传入结构化 `loras` 数组与可选 `lora_dir`。
- 启动 `sd-server.exe` 时自动推导公共 `--lora-model-dir`，并在 `/sdcpp/v1/img_gen` 请求中按 `stable-diffusion.cpp` 官方规范发送结构化相对路径 `lora` 数组（避免服务端忽略 prompt 内的 `<lora:...>` 标签）。
