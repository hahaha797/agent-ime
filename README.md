# 智能建议拼音（Agent IME）

面向 Ubuntu 22.04 Desktop（GNOME）的中文输入法。平时用 Rime 离线打拼音，遇到问题时按快捷键，让模型给出做法、理由和可直接使用的回复。结果在当前输入框附近预览，确认后再填入。

已在 Ubuntu 22.04.5 的 GNOME X11 会话验证注册。拼音、建议预览、翻页和切换焦点后取消均通过隔离 IBus 测试，建议接口使用本地模拟服务验证。

## 安装与启用

amd64 `.deb` 可从发布页下载，也可按下文从源码构建。 [GitHub Releases](https://github.com/hahaha797/agent-ime/releases)

在软件包所在目录运行以下命令。

```bash
sudo apt install ./agent-ime_0.1.1_amd64.deb
```

打开「设置 → 键盘 → 输入源」，在「中文（中国）」下添加「智能建议拼音」。用 `Super+Space` 切换输入源，输入拼音后按 `Space` 选字。

## 配置建议服务

```bash
agent-ime --configure
```

填入服务商提供的 OpenAI 兼容 API 地址（例如 `https://api.example.com/v1`）、模型名和 API 密钥。终端会隐藏密钥输入，配置保存在 `~/.config/agent-ime/config.json`，文件权限为 `0600`。设置了 `XDG_CONFIG_HOME` 时，以该目录为准。再次运行命令可修改或保留已保存的配置。

HTTP 会明文传输密钥和本次问题，配置时需要确认。服务支持 HTTPS 时，使用 HTTPS 地址即可。

## 在输入框里获取建议

1. 按 `Ctrl+Alt+J` 打开建议模式，在模式内输入问题。例如「客户问周五能不能交付，测试还没跑完，我该怎么回？」
2. 应用向 IBus 提供选区时，先选中文字再打开建议模式即可引用原文。引用聊天消息时，可以先把消息粘贴到支持选区的编辑框再选中。
3. 按 `Ctrl+Enter` 请求建议。长结果用 `PgUp` 或 `PgDn` 翻页。
4. 在最后一页按 `Enter` 填入「可选回复」。模型只给出建议时，会填入建议全文。按 `Esc` 取消，切换输入框或输入源也会清除本次建议。

建议服务只在你提交问题后调用。密码、PIN、应用标记的私密输入框和终端输入框禁用建议模式。断网时仍可使用拼音输入。

如需更换快捷键，在 `~/.config/agent-ime/settings.ini` 中设置，然后重启 IBus 或重新登录。

```ini
[ibus]
shortcut=Control+Alt+k
```

## 构建、测试与排查

在 Ubuntu 22.04 中安装构建依赖并打包。`librime-dev` 和拼音数据来自 `universe` 仓库。

```bash
sudo apt install build-essential pkg-config libglib2.0-dev libibus-1.0-dev librime-dev
make test
make deb
```

`make test` 运行模型后端的测试。构建好的 `.deb` 位于 `dist/`。卸载命令为 `sudo apt remove agent-ime`。

如果输入源列表未显示「智能建议拼音」，在 GNOME 桌面的终端重启 IBus 并检查注册状态，然后重新打开设置。也可以注销后重新登录。

```bash
systemctl --user restart org.freedesktop.IBus.session.GNOME.service
ibus list-engine | grep -F agent-ime
```

可以在终端直接测试模型服务配置。

```bash
printf '%s' '项目范围还没确定，我应该先确认什么？' | agent-ime
```

## 作者与许可

作者 [hahaha797](https://github.com/hahaha797)。项目使用 [GPL-3.0-or-later 许可证](LICENSE)。

欢迎提出建议，反馈可发送至 [1205574483@qq.com](mailto:1205574483@qq.com)。
