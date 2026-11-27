# SeedVR2 放大

## 范围

提供 `.Data/System/libnai_seedvr2.so`、Alt+4 页面、预览转送、输入图预览、倍率设置、取消和模型释放。

仓库只提供集成源码，不提供模型、PyTorch/Intel runtime 二进制或第三方推理实现的完整运行环境。正常文生图和离线补全不依赖这些可选组件。

## 模型

自行准备兼容模型到 `.Data/Models/Seedvr2/`，例如匹配的 SeedVR2 7B INT8 tensorwise/convrot safetensors 与对应 VAE。文件名可在页面中修改。INT8 支持不代表任意量化格式或任意模型都兼容。

请独立核对模型许可与来源，不把程序许可证视为模型授权。

## XPU 独立环境

运行目录结构：

```text
.Data/System/Seedvr2/
├── worker.py
├── python/                独立 CPython
├── packages/lib/          PyTorch XPU 等依赖
├── runtime/               Intel 原生运行库
├── engine/                推理代码与 OmniXPU
└── runtime-manifest.json
```

可以从自己已经安装并验证过的兼容推理环境进行离线复制：

```bash
python3 tools/prepare_seedvr2_runtime.py --from-comfy /path/to/working-install
```

准备工具不下载或安装包，不复制账号设置、工作流、模型和图片。复制完成后，程序运行不再访问原 ComfyUI 安装或 HTTP 服务。第三方源码及二进制仍遵循原许可。

当前环境布局按 CPython 3.13、Intel oneAPI compiler 2026.2 及相关运行库版本实现，不是任意 Python/oneAPI 版本的通用自动安装器。其他版本需调整并验证。XPU 还需要兼容 Intel GPU 和内核驱动。

复用常驻进程中的模型，并对相同输入、模型和倍率缓存 VAE 条件。默认分块 VAE；不强制 torch.compile。可用加速取决于硬件和实际运行库，不对所有设备提供固定速度保证。

## Vulkan

需要 Vulkan 开发头文件、SPIR-V 头文件和 glslc；执行：

```bash
HTTPS_PROXY=http://127.0.0.1:7890 bash tools/build_seedvr2.sh
```

固定 stable-diffusion.cpp PR #2300 提交 `fb08d3c2d2fdd99ca57d6e0a4427076955275bc3`，patched GGML 提交 `1e5639ec8f3aa05c17ecddb039b86a09134ff03c`。

程序运行 `.Data/System/Seedvr2/bin/sd-cli`，不要求 PyTorch。当前 Vulkan 每次请求重新创建上下文和加载模型，不具备 XPU 路径的常驻模型缓存。Flash Attention 和直接卷积采用 auto 探测。不能假设 Vulkan 与 XPU 速度或显存用量相同。

## 使用及限制

Alt+4 填写 PNG 路径，或从主预览页选择 SeedVR2 转送。设置 1～8 整数倍率、后端、种子及模型文件，按 F12 放大。正常保存后可恢复输入路径和参数。

输入图预览会随终端宽度左右或上下排版，支持原生图片后端和色块回退。图片和位置不变时不重复清图、重送。

输出像素面积限制为 16,777,216，但不保证显存足够。OOM 或错误会终止本应用的推理子进程；不会自动降低倍率重试或关闭外部服务。分块 VAE 不能保证主模型不 OOM。

当前按 RGB 处理，不保留输入透明通道。输出包含放大图、clean 副本、参数和日志。模型放大可能改变细节，不能当作精确无损恢复。
