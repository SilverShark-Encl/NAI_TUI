# 终端预览与快捷键

## 图像预览

布局与交互仍由 FTXUI 管理。第 0 页保留约 90% 预览框和底部四个按钮；新版可通过可选的 [Chafa](https://hpjansson.org/chafa/) CLI 绘制位图。没有 Chafa 或编码失败时，仍用 libpng 和真彩色 `▀` 色块，不影响原始 PNG。

| 终端 | `auto`（默认） |
|---|---|
| Windows Terminal（WT） | 终端回应支持 Sixel，且能确定字符格像素尺寸时，使用 Sixel；否则用色块 |
| Kitty | 识别直接 Kitty 会话后，使用 Kitty Graphics |
| Alacritty / 其他 | 用色块；不发送不确定的位图协议 |
| tmux / GNU Screen | 默认用色块，不尝试穿透复用器 |

### 启动与强制选择

```bash
# CachyOS / Arch WSL（本机已安装 Chafa 1.18.3）
sudo pacman -S --needed chafa

cd /path/to/NAI_TUI
./build/nai-tui                 # 自动选择
./build/nai-tui --preview kitty # 只在 Kitty 中强制使用
./build/nai-tui --preview sixel # 在支持 Sixel 的 WT 中尝试；仍需像素尺寸
./build/nai-tui --preview blocks # 明确使用色块
```

配置 JSON 也可设置 `"preview": "auto"`、`"kitty"`、`"sixel"` 或 `"blocks"`；CLI 优先。可选的 `NAI_CHAFA_PATH` 指向受信任的 Chafa **绝对可执行文件路径**；否则查找 `/usr/bin/chafa`、`/usr/local/bin/chafa` 或 `~/.local/bin/chafa`。Chafa 不是编译依赖，交付包不捆绑它。建议使用已验证的 1.18.3 或兼容版本。程序不会把 NovelAI Token 交给编码子进程。

位图在后台编码，等待时会先显示色块。切页、刷新或缩放会清掉旧图并按需重新绘制；Kitty 按本应用的图像 ID 删除，Sixel 通过重画终端的备用屏幕清理。若看到乱码或预览异常，先用 `--preview blocks`，再确认终端没有拦截协议或尺寸查询。色块预览需要包含 `▀` 的字体，并可用 `COLORTERM=truecolor ./build/nai-tui --preview blocks` 启用真彩色。

两种编码均已用实际 Chafa 验证。自动探测、页切换、清除和缩放已通过 WSL PTY 测试；尚未在 WT 和 Kitty 的宿主窗口逐一目视验收。要单独检查终端的位图支持，可在该终端直接运行 `chafa --format=sixels --size=60x20 /path/to/image.png`（WT）或 `chafa --format=kitty --size=60x20 /path/to/image.png`（Kitty）。

## 快捷键

- `Alt+0` 预览，`Alt+1` 正面，`Alt+2` 负面，`Alt+3` 参数。
- `Alt+Shift+Enter` 生成，应用识别 CSI-u `ESC[13;4u` 和 modifyOtherKeys `ESC[27;4;13~`。
- `F12` 也会生成；`Alt+Enter` 不会触发生成。

传统终端编码可能把带 Shift 的 Enter 合并为普通 Enter，也可能被终端自身的操作拦截。遇到这种情况，把 `Alt+Shift+Enter` 绑定为发送 **F12 序列 `ESC[24~`**。以下是可手动合并的示例，不会由客户端写入系统设置。若已有相同键位，请用新映射替换冲突项。

### Windows Terminal

将以下条目分别加入设置 JSON 的 `actions` 和 `keybindings`（保留已有条目）：

```json
{
  "actions": [
    { "id": "User.NaiGenerate", "command": { "action": "sendInput", "input": "\u001b[24~" } }
  ],
  "keybindings": [
    { "id": "User.NaiGenerate", "keys": "alt+shift+enter" }
  ]
}
```

### Kitty

```conf
map alt+shift+enter send_text all \x1b[24~
```

### Alacritty

```toml
[[keyboard.bindings]]
key = "Return"
mods = "Alt|Shift"
chars = "\u001b[24~"
```

如果桌面或终端拦截了 `Alt+数字`，取消对应冲突绑定，或用鼠标点击顶部工作区。也可以在参数页使用 Generate 按钮，不依赖终端的修饰键编码。
