# 智能建议拼音（Agent IME）

面向 Ubuntu 22.04 Desktop（GNOME）的中文输入法。平时用 Rime 离线打拼音，遇到问题时按快捷键，让模型给出做法、理由和可直接使用的回复。结果在当前输入框附近预览，确认后再填入。

[v0.1.6 发布说明](https://github.com/hahaha797/agent-ime/releases/tag/v0.1.6) · [下载 Ubuntu 22.04 amd64 安装包](https://github.com/hahaha797/agent-ime/releases/download/v0.1.6/agent-ime_0.1.6_amd64.deb)

v0.1.6 修复了模型只返回与 Rime 普通候选相同的文字时，`Tab` 无推荐可选的问题。首次响应成功且筛选后没有可用项时，输入法会在剩余时间充足的情况下再请求一次。新推荐出现后可按 `Tab` 上屏。

已在 Ubuntu 22.04.5 的 GNOME X11 会话验证输入源注册。隔离 IBus 测试使用本地模拟接口，覆盖长拼音、普通候选为空、预测重试和连续按 `Tab` 上屏。

## 本地双行候选与连续预测

候选窗跟随输入光标，显示在光标下方；靠近屏幕底部时自动移到上方，并适配 GNOME 缩放显示。候选窗分为两行：上行是 Rime 普通候选，使用数字键、空格或鼠标选字，`PgUp` / `PgDn` 翻页；下行是 AI 预测推荐。**AI 预测默认关闭**，下行显示「AI 预测已关闭」，不会因日常输入请求模型服务。

![浅色双行候选与本地纠错](docs/candidates-correction.png)

本地拼音纠错默认开启。常见的单次漏键、多按一个字母、相邻字母颠倒和同排邻键误按，会在普通候选后补充最多两项带「〔纠错〕」标记的词；按该项数字或点击即可一次提交整段，例如 `nihap` →「你好」、`zhongguoo` →「中国」。普通候选排序和空格选字保持原有行为，补充项仅在第一页显示。纠错读取本地词库与词频，覆盖常用的 2–6 字词、4–32 个小写拼音字母及一处按键错误；密码、私密字段和终端不显示补充纠错。长句、多处错误和未收录的词可能没有纠错项。

可在 `~/.config/agent-ime/settings.ini` 中单独关闭本地纠错，然后重新登录或重启 IBus：

```ini
[correction]
enabled=false
```

开启预测后，每次修改拼音都会重新计时，默认停顿 500 毫秒后发出请求。继续输入或离开输入框会取消旧请求。`Tab` / `Alt+1` 接受第一项，`Alt+2` / `Alt+3` 接受其余推荐，也可鼠标点击。接受一项后立即请求下一段，结果出现后可再次按 `Tab` 接受并继续。密码、PIN、私密输入框和终端禁用预测和历史记录。

长串拼音和 Rime 普通候选为空时都可预测。每次请求支持最多 1024 个原始拼音字符，可附上当前页最多五项普通候选提示，每项截取到 240 个字符。每条 AI 推荐最多 120 个字符。预测使用本轮近期已上屏的片段作为上下文，接受推荐后的续写根据该上下文继续。

本地向量检索会把相关的历史输入排到更前面。历史从启用预测后新上屏的文字开始积累，保存在 `$XDG_DATA_HOME/agent-ime/prediction-history.sqlite3`，默认位于 `~/.local/share/agent-ime/prediction-history.sqlite3`。历史库仅用于本机检索和排序。

要启用预测，先运行 `agent-ime --configure`，再编辑 `~/.config/agent-ime/settings.ini` 并重新登录或重启 IBus：

```ini
[prediction]
enabled=true
delay_ms=500
```

改成 `enabled=false` 并重启 IBus 即关闭预测。如需清空历史，可以在关闭预测后删除数据库及同目录下可能存在的 `prediction-history.sqlite3-journal`。双行窗口使用 GTK3，适用于本机 GNOME X11 会话。

也可安装到当前用户目录。先安装下文的构建与词库依赖，在源码目录运行：

```bash
make
/usr/bin/python3 install-user.py --activate
```

程序位于 `~/.local/lib/agent-ime`，命令位于 `~/.local/bin/agent-ime`，IBus 组件位于 `~/.local/share/ibus/component/agent-ime.xml`。安装器会让 GNOME IBus 优先搜索用户组件，并重启服务。系统包和用户版同时存在时，输入源会从用户目录加载。输入源名称是「智能建议拼音」，用 `Super+Space` 切换。

常规安装使用系统库和 `/usr/share/rime-data`。`build/runtime/usr` 是可选的本地依赖目录，不包含在仓库中；已有该目录时，安装器会复制其中的 Rime 数据与部分运行库。再次运行安装命令可更新程序并保留已有设置。

## 安装与启用

使用上方链接下载 amd64 `.deb`，也可以按下文从源码构建。在软件包所在目录运行以下命令。

```bash
sudo apt install ./agent-ime_0.1.6_amd64.deb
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
sudo apt install build-essential pkg-config libglib2.0-dev libibus-1.0-dev librime-dev libgtk-3-dev ibus librime-data rime-data-luna-pinyin python3-gi gir1.2-ibus-1.0 gir1.2-gtk-3.0 xvfb
make test
make test-engine
make test-correction
make test-popup
make deb
```

`make test` 运行模型后端的测试。`make test-engine` 使用临时 IBus 会话和本地模拟接口，验证离线选字、本地纠错、默认关闭预测、预测选择与取消，不触碰当前桌面输入源；需安装 `python3-gi`、`gir1.2-ibus-1.0`、`gir1.2-gtk-3.0`。`make test-correction` 验证真实词库纠错、正常拼音保护与性能，读取 `AGENT_IME_RIME_DATA` 或 `/usr/share/rime-data`。`make test-popup` 使用 Xvfb 验证 1× / 2× 缩放下的光标定位、移动跟随及屏幕边缘处理，需安装 `xvfb`。构建好的 `.deb` 位于 `dist/`。系统软件包的卸载命令为 `sudo apt remove agent-ime`。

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
