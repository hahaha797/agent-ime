# 小灯输入法（Xiaodeng IME）

[English](README.en.md) · [最近正式版 v0.1.9 安装包](https://github.com/hahaha797/agent-ime/releases/download/v0.1.9/agent-ime_0.1.9_amd64.deb) · [v0.1.9 发布说明](https://github.com/hahaha797/agent-ime/releases/tag/v0.1.9)

小灯是 Ubuntu 桌面上的中文输入法，使用 IBus 和 Rime 提供离线拼音、候选和本地纠错。可选的 AI 预测支持连续按 `Tab` 续写，也可以在输入框里主动请求写作建议。框选截图后可直接粘贴图片，还可以录制屏幕或窗口。

**已验证环境** Ubuntu 22.04.5 LTS · GNOME X11 · amd64

![Rime 拼音候选、纠错项和 AI 推荐栏演示](docs/candidates-correction.png)

## 快速开始

下载上方的 `.deb`。在软件包所在目录打开终端并安装。

```bash
sudo apt install ./agent-ime_0.1.9_amd64.deb
```

在「设置 → 键盘 → 输入源 → 中文（中国）」添加「小灯输入法」，按 `Super+Space` 切换。输入拼音后按空格或数字键选字，按 `PgUp` / `PgDn` 翻页。拼音和本地纠错开箱可用，例如 `nihap` 可以出现「你好〔纠错〕」。

| 功能 | 用法 |
| --- | --- |
| 写作建议 | `Ctrl+Alt+J` 打开，输入问题，`Ctrl+Enter` 请求建议。用 `Enter` 确认上屏，`Esc` 取消 |
| AI 续写 | 开启预测后，`Tab` / `Alt+1` 接受第一项，`Alt+2` / `Alt+3` 选择其他项 |
| 普通截图 | `Ctrl+Alt+P` 或 `agent-ime --screenshot` |
| 直接框选截图 | `agent-ime --region-screenshot`，可在 GNOME 自定义快捷键中绑定 `F7` |
| 开始或停止录屏 | `Ctrl+Alt+R` 或 `agent-ime --record` |

输入法快捷键在小灯输入法激活且编辑框聚焦时生效。终端命令可在当前 GNOME 会话中单独运行。

## 中英文输入（源码构建 v0.1.10）

单按左、右 `Shift`，或按 `Ctrl+Space`，即可切换中英文。也可以点击输入法菜单中的「中文输入 / 英文输入」切换。状态显示为「中 / EN」。`Shift` 与字母等其他按键组合时照常输入大写，不触发切换。

英文模式直接输入英文字母、数字和英文标点，空格、Tab、回车及应用快捷键照常使用；中文候选、本地纠错和中文 AI 自动预测暂停。切回中文后按已有设置恢复。切换时若有未上屏拼音，会按原始拼音上屏，避免丢失输入。英文模式下仍可主动使用写作建议和截图、录屏快捷键。

默认以中文启动；若希望启动时使用英文，可在 `~/.config/agent-ime/settings.ini` 中设置，然后重启 IBus：

```ini
[input]
mode=english
```

改成 `mode=chinese` 可恢复默认中文。源码构建安装方法见下文。

## Ubuntu 26.04 / Wayland 本地适配

在 Wayland 会话（包括通过 Xwayland 启动引擎）使用 GNOME/IBus 原生候选界面，避免 GTK 独立候选窗无法跟随光标的问题。X11 会话继续使用原有候选窗。原生候选界面支持拼音、本地纠错、翻页和键盘选字；AI 推荐通过原生辅助文字显示，仍可按 Tab / Alt+数字选择。

用户目录安装：`make` 后执行 `/usr/bin/python3 install-user.py --activate`，按 Super+Space 切换。详见 [Ubuntu 26.04 / Wayland 适配说明](docs/ubuntu-26.04-wayland.md)，包含安装、AI 预测、截图快捷键、测试结果及已知限制。

## 截图与录屏

框选时拖动鼠标，松开后保存。按 `Esc` 取消会保留原剪贴板。普通截图和框选截图都保存 PNG 到系统「图片」目录的 `Agent IME` 子目录，并复制图片到剪贴板。看到桌面通知后，可在支持图片粘贴的应用中按 `Ctrl+V`。

如需用全局 `F7` 框选，在「设置 → 键盘」添加自定义快捷键，命令填写 `agent-ime --region-screenshot`，然后按 `F7` 完成绑定。用户目录安装也可以填写 `~/.local/bin/agent-ime` 对应的绝对路径。

开始录屏时，在 GNOME 授权界面选择屏幕或窗口。再次运行 `agent-ime --record` 即可停止，画面保存为 WebM，文件位于系统「视频」目录的 `Agent IME` 子目录。桌面通知会显示操作结果。

## 配置 AI

```bash
agent-ime --configure
```

填写 OpenAI 兼容 API 地址（例如 `https://api.example.com/v1`）、模型名和 API 密钥。终端会隐藏密钥输入，配置文件保存在 `~/.config/agent-ime/config.json`，权限为 `0600`。通过 HTTP 连接时，配置命令会要求确认明文传输。

**AI 预测默认关闭。** 要启用，在 `~/.config/agent-ime/settings.ini` 中加入以下设置，然后重启 IBus 或重新登录。

```ini
[prediction]
enabled=true
delay_ms=500
```

预测在停止输入后发起请求。模型收到当前拼音、最多五项 Rime 候选提示和本轮近期上屏片段。接受推荐后会请求下一段，可以接着按 `Tab`。建议模式只发送你主动提交的问题。密码、PIN、应用标记的私密字段和终端禁用 AI 与预测历史。

启用预测后，新上屏的文字用于本机检索和排序，数据库默认位于 `~/.local/share/agent-ime/prediction-history.sqlite3`，受 `XDG_DATA_HOME` 配置影响。关闭预测并重启 IBus 后，可删除数据库及可能存在的 `-journal` 文件来清除历史。

应用提供选区时，可以先选中文字再打开建议模式。长建议用 `PgUp` / `PgDn` 翻页，在最后一页按 `Enter` 插入「可选回复」或建议全文。自定义输入法快捷键可编辑设置文件的 `[ibus]` 下的 `shortcut`、`screenshot_shortcut`、`record_shortcut`。本地纠错可通过 `[correction]` 下的 `enabled=false` 关闭。

## 构建与排查

Ubuntu 22.04 的 `universe` 仓库提供 Rime 开发包、词库和 `gnome-screenshot`。

```bash
sudo apt install build-essential pkg-config libglib2.0-dev libibus-1.0-dev libgtk-3-dev \
  librime-dev ibus librime-data rime-data-luna-pinyin python3-gi gir1.2-ibus-1.0 \
  gir1.2-gtk-3.0 gir1.2-gdkpixbuf-2.0 gir1.2-gstreamer-1.0 gnome-screenshot \
  xdg-desktop-portal xdg-desktop-portal-gnome gstreamer1.0-pipewire \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good xvfb
make deb
make test test-engine test-correction test-popup
```

安装包位于 `dist/`。也可以执行 `make`，再运行 `/usr/bin/python3 install-user.py --activate` 安装到当前用户目录。输入源列表未显示小灯时，在 GNOME 终端重启 IBus，再重新打开设置。

```bash
systemctl --user restart org.freedesktop.IBus.session.GNOME.service
ibus list-engine | grep -F agent-ime
```

测试覆盖离线拼音与纠错、模拟接口上的预测重试和续写，以及 Xvfb 下的候选窗定位与缩放。CLI 和系统包名称均为 `agent-ime`，可用 `sudo apt remove agent-ime` 卸载系统包。

## 反馈与许可

欢迎报告问题或提出建议。提交问题时可附上 Ubuntu 版本、桌面会话和复现步骤。 [GitHub Issues](https://github.com/hahaha797/agent-ime/issues) · [邮件反馈 1205574483@qq.com](mailto:1205574483@qq.com)

作者 [hahaha797](https://github.com/hahaha797)。代码使用 [GPL-3.0-or-later](LICENSE) 许可证。
