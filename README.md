# NAI TUI

基于 C++20、FTXUI、libcurl 和 SQLite 的 NovelAI 终端客户端，面向 Linux。支持离线标签补全、文生图、多种终端预览和可选的 SeedVR2 图片放大。

本项目为非官方工具，与 NovelAI、Anlatan、ByteDance 或其他服务商不存在隶属或背书关系。使用前请阅读 [免责声明](DISCLAIMER.md)、[许可证](LICENSE) 和 [第三方说明](THIRD_PARTY_NOTICES.md)。

## 功能

- 正负提示词独立编辑，支持中文、单词边界折行、Home/End、轻量 Vim 风格 Normal/Insert 模式和 dd 删行。
- 英文标签、别名、中文补全及共现关联推荐，查询完全离线。
- NovelAI 官方 multipart 与部分兼容第三方 JSON 接口，后台生成、取消与参数保存。
- Kitty、Sixel、X11 w3m 原生图片预览，以及色块回退；相同图片不在每次 UI 刷新时清除重画。
- 大 PNG 逐行读取缩略图，避免按原尺寸完整分配 RGBA 预览缓存；原图不修改。
- 保存原始 PNG、移除附加元数据的 clean 副本和实际请求参数。
- 可替换共享库位于 `.Data/System/`。
- 可选 SeedVR2 XPU/Vulkan 放大页面，支持匹配的 INT8 tensorwise/convrot 模型。模型和推理环境需自行准备。

## 从源码构建

推荐 Debian 12+/Ubuntu 24.04+ 或具有对应开发包的 Linux。以下命令不下载模型、不调用付费 API。

```bash
git clone git@github.com:SilverShark-Encl/NAI_TUI.git
cd NAI_TUI

sudo apt update
sudo apt install build-essential cmake ninja-build pkg-config python3 \
  libcurl4-openssl-dev libzip-dev libpng-dev libsqlite3-dev \
  nlohmann-json3-dev libx11-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
./build/nai-tui --no-proxy
```

FTXUI 的固定版本原始源码已放在 vendor/，常规构建无需联网抓取该依赖。系统开发包仍需安装。构建细节和可选组件见 [构建说明](BUILDING.md)。

## 准备离线词库

仓库不包含数据库本体。使用内置下载器主动下载固定版本：

```bash
python3 tools/download_data.py --proxy ''
# 如需代理，自行填写地址：
# python3 tools/download_data.py --proxy http://127.0.0.1:7890
python3 tools/download_data.py --verify-only
./build/nai-tui data-info
./build/nai-tui suggest --prompt '蓝发' --limit 5
```

下载器检查文件大小、SHA-256、SQLite 结构和记录数。来源及数据许可说明见下载器中的固定清单；程序许可证不等于数据许可证。只有下载需要网络，查词不需要 Key 或在线服务。

## 使用

| 按键 | 操作 |
| --- | --- |
| Alt+0 / 1 / 2 / 3 / 4 | 预览 / 正面提示词 / 负面提示词 / 参数 / SeedVR2 |
| F12 / Alt+Shift+Enter | 发起生成；SeedVR2 页为放大 |
| Tab / Shift+Tab | 参数页切换焦点，提示词页 Tab 接受候选 |
| Ctrl+N / Ctrl+P | 切换候选 |
| F2 / Ctrl+Space | 手动补全 |
| Ctrl+R | 查询关联标签 |
| Esc | 进入 Normal 模式 |
| i / a / I / A | 回到插入模式 |
| dd | Normal 模式删除原始文字行 |
| Home / End | 原始文字行首 / 行尾 |
| Ctrl+Q | 正常退出 |

鼠标操作已禁用。建议终端至少 80×24。真实生图需自行填写接口、模型标识及 Key，可能消耗额度。程序不自动重试；取消本地传输不保证服务器停止计算或退款。

**API Key 会以明文保存到本机 `.Data/config.json`。** 输入界面遮蔽显示不等于磁盘加密。不要提交或分享使用后的整个 `.Data/`。生成前、手动保存和正常退出会保存配置；外部恢复配置后，旧会话会拒绝覆盖并提示重新加载。

详细操作见 [使用说明](使用说明.md)，终端兼容见 [TERMINALS.md](TERMINALS.md)，SeedVR2 设置见 [SEEDVR2.md](SEEDVR2.md)。

## 数据与模块位置

```text
NAI_TUI/
├── build/nai-tui
├── .Data/
│   ├── config.json
│   ├── data/
│   ├── outputs/
│   ├── Models/Seedvr2/
│   └── System/
│       ├── libnai_core.so
│       ├── libnai_preview.so
│       ├── libnai_seedvr2.so
│       ├── libnai_app.so
│       └── Seedvr2/            可选的独立推理环境
└── src/ include/ tests/ tools/ vendor/
```

仓库只提交源码、测试、公开配置示例、文档和依赖许可。配置、Key、模型、离线数据本体、运行环境二进制、构建产物和个人图片均被排除。

默认开发构建保留本地代理默认值，可用 --no-proxy 直连；公开 release 构建可设置 `-DNAI_PORTABLE_RELEASE=ON` 使用无代理的初始配置。编译选项不改变用户已经保存的配置。
