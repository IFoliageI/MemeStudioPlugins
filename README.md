# MiniMax-H3-Image 本地绘图插件 (`memestudio.minimax-h3-image`)

本插件以原生 C++20 直接托管 `stable-diffusion.cpp` 的 `sd-server.exe` 进程，为 `MemeStudio` 提供基于 **MiniMax-H3-Image** 的本地离线文生图与原生多参考图编辑（最多 16 张参考图，支持 `<Picture 1>`、`<Picture 2>` 编号）能力，无需 Python 运行时。

## 所需模型组件

根据 [stable-diffusion.cpp MiniMax-H3-Image 官方文档](https://github.com/leejet/stable-diffusion.cpp/blob/master/docs/models/minimax_h3_image.md)，需要以下组件：

1. **扩散模型 (`--diffusion-model`)**：MiniMax-H3-Image 6 步 PDD 单文件权重（如 `MiniMax-H3-Image-UD-Q4_K_XL.gguf` / `minimax_h3_image_pruned_bf16.safetensors` / INT8 ConvRot）。
2. **专用 2D VAE (`--vae`)**：`minimax_h3_image_vae_fp16.safetensors`（需使用图像专用 VAE，不可混用视频 VAE）。
3. **文本编码器 (`--llm`)**：支持三种方案任选其一：
   - 官方 `Qwen3-VL-32B`（`qwen3vl_32b_minimax_h3-*.gguf`）；
   - 轻量化 `P-H3-Image` 文本编码器（Qwen3-VL-4B 含内置连接器，仅约 5 GB）；
   - 通用 `Qwen3-VL-4B / 8B` 搭配下方 `--embeddings-connectors` 连接器 / ClipProj 投影矩阵。
4. **文本连接器 (`--embeddings-connectors`，可选)**：当 `--llm` 使用独立 `Qwen3-VL-4B/8B` 时指定 P-H3 `text_connector` 或 `mmh3-4b/8b-ClipProj` 权重。
5. **视觉投影 (`--llm_vision`，可选)**：当 `--llm` 不含视觉塔且需要多参考图编辑时指定对应的 `mmproj-*.gguf`。

## 参数与分辨率说明

- **6 步 PDD 官方预设**：默认启用官方 `euler` + `steps=6` + `CFG=1.0` + 6 步 PDD `custom_sigmas` 调度表。
- **32px 对齐与推荐画布**：宽高需为 `32` 的整数倍（`256..4096`，最大 2000 万像素）；`auto` 默认采用官方推荐起始尺寸 `2048x2048`，并默认启用 **VAE 分块 (`--vae-tiling`)** 与 **CPU 卸载 (`--offload-to-cpu`)** 降低显存峰值。

## 架构与数据隔离保证

- **零安装目录写入**：所有配置文件（`minimax-h3-image-config.json`）与运行日志（`sd-server.log`）统一存放在 `%LOCALAPPDATA%\MemeStudio\plugins\memestudio.minimax-h3-image\`。
- **冷启动防死端口**：`session_takeover` 落盘时恒写为 `false`，杜绝冷启动或异常退出残留不可达端点。

## LoRA 挂载支持

- 支持在面板 **「LoRA 挂载 (可选)」** 中直接添加一个或多个 `.safetensors` LoRA 文件（格式 `路径:权重`，多条以分号 `;` 分隔，例如 `D:\loras\style.safetensors:0.8; D:\loras\edit.safetensors:1.0`），或在 `configure` JSON 中传入结构化 `loras` 数组与可选 `lora_dir`。
- 启动 `sd-server.exe` 时自动推导公共 `--lora-model-dir`，并在 `/sdcpp/v1/img_gen` 请求中按 `stable-diffusion.cpp` 官方规范发送结构化相对路径 `lora` 数组（避免服务端忽略 prompt 内的 `<lora:...>` 标签）。
