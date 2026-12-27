# Z-Image 本地绘图插件 (`memestudio.z-image`)

本插件以原生 C++20 直接托管 `stable-diffusion.cpp` 的 `sd-server.exe` 进程，为 `MemeStudio` 提供基于 **Z-Image** 与 **Z-Image-Turbo** 的本地离线文生图与图生图（`init_image` + `strength`）能力，无需 Python 运行时。

## 所需模型组件

根据 [stable-diffusion.cpp Z-Image 官方文档](https://github.com/leejet/stable-diffusion.cpp/blob/master/docs/models/z_image.md)，Z-Image 需要以下 3 个组件（无需 `mmproj` 视觉投影文件）：

1. **扩散模型 (`--diffusion-model`)**：`Z-Image-Turbo`（推荐 8 步极速出图，GGUF 或 Safetensors）或 `Z-Image` Base 权重。
2. **FLUX VAE (`--vae`)**：`ae.safetensors` 或 `ae.sft`。
3. **文本编码器 (`--llm`)**：`Qwen3-4B`（GGUF 如 `Qwen3-4B-Instruct-2507-Q4_K_M.gguf` 或 `qwen_3_4b.safetensors`）。

## 使用说明

1. 将 `plugins/z-image/` 放入 `MemeStudio.exe` 同级的 `plugins/` 目录并在 **插件管理** 中启用。
2. 点击顶部扩展栏 **Z-Image…** 选择本地 `sd-server.exe` 与模型组件路径（支持一键扫描模型目录，自动识别 GGUF / Safetensors / `.sft` 权重与 Turbo 模型）。
3. 按需选择 **Turbo 8步极速采样**（默认 `8` 步 / `CFG 1.0`；取消勾选则使用自定义步数与 CFG，Z-Image Base 推荐 `20` 步 / `CFG 5.0`）、**低显存 CPU 卸载**（`--offload-to-cpu`，4GB 显存即可运行）及图生图重绘强度（`strength`）。
4. 点击 **启动引擎并接管**：插件以**非破坏性会话端点**临时接管当前连接（绝不覆盖用户保存的商业 API 地址与密钥）；点击 **停止并释放显存** 即可一键终止 `sd-server.exe` 子进程。

## 架构与数据隔离保证

- **零安装目录写入**：所有配置文件（`z-image-config.json`）与运行日志（`sd-server.log`）统一存放在 `%LOCALAPPDATA%\MemeStudio\plugins\memestudio.z-image\`，支持安装在只读 `C:\Program Files\` 目录。
- **冷启动防死端口**：`session_takeover` 落盘时恒写为 `false`，杜绝冷启动或子进程异常退出时残留不可达的本地端点。
- **容错模型扫描**：目录内若存在下载未完成或损坏的 `.gguf` 文件，扫描器仅跳过该损坏文件并记录于 `skipped_corrupt_files`，不会中断同目录有效模型的识别。

## LoRA 挂载支持

- 支持在面板 **「LoRA 挂载 (可选)」** 中直接添加一个或多个 `.safetensors` LoRA 文件（格式 `路径:权重`，多条以分号 `;` 分隔，例如 `D:\loras\style.safetensors:0.8; D:\loras\edit.safetensors:1.0`），或在 `configure` JSON 中传入结构化 `loras` 数组与可选 `lora_dir`。
- 启动 `sd-server.exe` 时自动推导公共 `--lora-model-dir`，并在 `/sdcpp/v1/img_gen` 请求中按 `stable-diffusion.cpp` 官方规范发送结构化相对路径 `lora` 数组（避免服务端忽略 prompt 内的 `<lora:...>` 标签）。
