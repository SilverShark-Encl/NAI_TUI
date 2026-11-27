# Third-party notices

本项目源码许可证见 LICENSE。以下组件、数据和模型遵循各自许可，本项目不为其重新授权。

- FTXUI v6.1.9，MIT，Arthur Sonzogni and contributors：https://github.com/ArthurSonzogni/FTXUI 。仓库包含固定原始源码和许可证；构建侧扩展由 cmake/ 应用。
- nlohmann/json，MIT，Niels Lohmann：https://github.com/nlohmann/json 。系统开发包提供实现；许可证副本位于 licenses/。
- libcurl，curl license：https://curl.se/docs/copyright.html 。
- libpng，libpng license：https://libpng.org/pub/png/src/libpng-LICENSE.txt 。
- libzip，BSD-3-Clause：https://libzip.org/license/ 。
- SQLite，public domain：https://sqlite.org/copyright.html 。
- 可选 Chafa，LGPLv3+：https://hpjansson.org/chafa/ 。
- 可选 w3m 图像工具、X11 及其他系统依赖，遵循发行包的原始许可。

## 数据和协议参考

- 协议及离线数据结构参考 Aaalice_NAI_Launcher：https://github.com/Aaalice233/Aaalice_NAI_Launcher 。参考程序许可不自动覆盖其使用的所有外部数据。
- 中英词典来源：https://github.com/ffdkj/ffdkj-Danbooru_Tag-Chinese-English-Translation-Table 。
- 共现数据来源：https://github.com/newtextdoc1111/danbooru-tag-csv 。

固定版本、URL、哈希、结构和已知许可状态保存在 tools/download_data.py。部分数据源许可未明确声明，不应推定为 MIT。数据库本体不提交到本仓库。

## 可选 SeedVR2

- stable-diffusion.cpp，MIT：https://github.com/leejet/stable-diffusion.cpp ，PR #2300，固定版本见 SEEDVR2.md。
- patched GGML，MIT：https://github.com/leejet/ggml 。
- ComfyUI 推理代码：https://github.com/Comfy-Org/ComfyUI ，其 GPL 等原始许可适用于自行复制的 engine/ 源码。
- Python、PyTorch XPU、OmniXPU、Intel runtime 和模型权重分别遵循原始组件及发行包许可。

仓库仅提交集成代码和准备工具，不提交这些大型推理环境或模型。自行复制或重新分发时须保留对应许可和权利信息。
