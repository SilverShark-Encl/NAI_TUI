# 构建说明

## 基本环境

- Linux x86-64；其他架构需自行验证。
- C++20 编译器，例如 GCC 12+。
- CMake 3.24+、Ninja、pkg-config、Python 3。
- libcurl 7.85+、libzip、libpng、支持 FTS5 的 SQLite3、nlohmann/json 3.11+。
- 可选：X11 开发包，用于 w3m 预览的窗口尺寸探测。

Ubuntu 24.04 / Debian 12 示例：

```bash
sudo apt install build-essential cmake ninja-build pkg-config python3 \
  libcurl4-openssl-dev libzip-dev libpng-dev libsqlite3-dev \
  nlohmann-json3-dev libx11-dev
```

Arch 系示例：

```bash
sudo pacman -S --needed gcc cmake ninja pkgconf python curl libzip libpng sqlite nlohmann-json libx11
```

## 构建与测试

在仓库根目录执行，建议使用 build/ 作为构建目录。默认程序会把 build/bin 下可执行文件的父目录作为应用根目录。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
./build/nai-tui --no-proxy
```

不需要 Key、模型或完整词库也能编译和运行自动化测试。HTTP 测试使用本地 mock，界面测试使用 PTY。完整词库存在时会额外注册真实词库离线测试。终端协议测试不代替所有真实终端的图形显示验收。

FTXUI v6.1.9 固定原始源码位于 vendor/ftxui/。构建只对 build/ 内的副本应用本项目扩展，不修改 vendor/；请勿用已打补丁的工作树替换原始 vendor 文件。

## 运行模块

| CMake 目标 | 产物 | 职责 |
| --- | --- | --- |
| nai-tui | build/nai-tui | 共享库加载器 |
| nai_core | .Data/System/libnai_core.so | 配置、词库、生图、输出 |
| nai_preview | .Data/System/libnai_preview.so | PNG 解码和终端原生预览 |
| nai_seedvr2 | .Data/System/libnai_seedvr2.so | 放大任务和进程管理 |
| nai_app | .Data/System/libnai_app.so | TUI 和命令行入口 |
| nai-seedvr2 | build/nai-seedvr2 | 单次放大命令行工具 |

可单独构建目标，例如 `cmake --build build --target nai_preview --parallel 4`。替换兼容库后重启生效，不支持热更新；C++ 接口变化时应同时重建依赖模块。

安装到指定目录：

```bash
cmake --install build --prefix "$PWD/install"
./install/bin/nai-tui --no-proxy
```

安装会复制程序和功能库，不自动携带全部系统动态库、数据库、模型或 SeedVR2 环境。

## 可选原生预览

安装发行版的 Chafa、w3m 图像工具；不同发行版可能将 w3mimgdisplay 放在单独的图像支持包。

```bash
./build/nai-tui --preview auto --no-proxy
./build/nai-tui --preview kitty --no-proxy
./build/nai-tui --preview sixel --no-proxy
./build/nai-tui --preview w3m --no-proxy
./build/nai-tui --preview blocks --no-proxy
```

Kitty/Sixel 需要对应终端支持。w3m 需要 X11 DISPLAY、合适的终端窗口尺寸及兼容的图像绘制行为。可用 NAI_CHAFA_PATH、NAI_W3MIMGDISPLAY 指定明确的可执行文件路径。程序不会在不可信的当前目录搜索 helper。

## SeedVR2

基本构建不包含推理模型或环境。可选后端说明见 [SEEDVR2.md](SEEDVR2.md)。

Vulkan 还需 Vulkan 开发头文件、SPIR-V 头文件、glslc。主动构建固定版本引擎：

```bash
HTTPS_PROXY=http://127.0.0.1:7890 bash tools/build_seedvr2.sh
```

不需要代理时设置 HTTPS_PROXY 为空。引擎输出到 .Data/System/Seedvr2/bin/sd-cli，编译缓存位于 build/vulkan/，原始源码位于 source/。

## 打包

源码包：

```bash
python3 tools/package_linux.py
```

精简二进制包的辅助工具为 tools/package_release.py，需要先准备单独的 release 构建、Chafa、w3mimgdisplay、patchelf 及兼容的系统共享库。它是当前 Linux 打包流程的工具，不是跨发行版交叉编译器。

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNAI_PORTABLE_RELEASE=ON \
  -DNAI_MODULE_OUTPUT_DIR="$PWD/build-release/modules"
cmake --build build-release --target nai-tui nai-seedvr2 --parallel 4
python3 tools/package_release.py --build build-release --tools /path/to/prepared/usr --output dist
python3 tools/verify_release.py dist/nai-tui-1.0.0-linux-x86_64-basic-20261127.tar.gz
```

打包工具采用白名单，不直接打包用户 .Data/；含离线数据库的发行包还需要先准备并校验这些数据库。它会检查配置、模型、图片及本机路径泄漏。打包工具对 Linux ELF loader、系统许可证和 CA 文件布局有约定，在其他发行版应核对并调整。重新发布第三方运行库和数据前，需遵守对应许可，不能将本项目 MIT 许可视为所有依赖的授权。

现成 Linux 二进制仍受 CPU 指令集、内核、GPU 驱动和运行库兼容性限制。源代码推荐在目标环境重新构建。
