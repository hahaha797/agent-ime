# Ubuntu 26.04 / Wayland 适配说明

## 环境与改动

本次适配在 Ubuntu 26.04.1 LTS、GNOME Wayland、amd64 上验证，基于源码 v0.1.10。

- Wayland 会话使用 GNOME/IBus 原生候选界面，避免独立 GTK 候选窗无法按全局坐标定位的问题。即使引擎使用 Xwayland 后端，仍按 Wayland 会话处理。
- X11 会话继续使用原来的 GTK 候选窗。
- 修正原生候选表翻页后的鼠标候选索引：IBus 返回表内绝对位置，Rime 需要当前页内位置；忽略用于翻页的占位候选。
- 集成测试显式启动隔离引擎并设置隔离总线的全局引擎，兼容新版 IBus。默认禁用测试显示连接，避免 GTK 自动连接真实 Wayland 会话。

原生候选界面保留拼音、本地纠错、翻页与数字键选字。AI 推荐由辅助文字显示第一项；Tab / Alt+1 接受第一项，Alt+2 / Alt+3 可选择其他项。其布局与 X11 下独立的双栏候选窗不同。

## 构建与用户目录安装

先按主 README 的“构建与排查”安装依赖，再在仓库根目录执行：

```bash
make
/usr/bin/python3 install-user.py --activate
```

此安装方式将程序放在 `~/.local/lib/agent-ime`，命令位于 `~/.local/bin/agent-ime`。安装脚本添加用户级 IBus 组件、systemd 环境配置和 GNOME 输入源，保留已有输入源。AI 预测默认关闭，不附带 API 地址或密钥。

按 Super+Space 切换到小灯输入法。输入 `nihao` 后按空格，应上屏“你好”；单按 Shift 或 Ctrl+Space 切换中英文。

输入源未显示时，关闭系统设置窗口，执行：

```bash
ibus write-cache
systemctl --user restart org.freedesktop.IBus.session.GNOME.service
ibus list-engine | grep -F agent-ime
```

等待 IBus 启动完成后重新打开设置。需要时可运行 `ibus engine agent-ime`；刚重启时若提示操作取消，待引擎初始化后重试。

也可生成系统安装包：

```bash
make VERSION=0.1.10+ubuntu26.04.1 deb
sudo apt install ./dist/agent-ime_0.1.10+ubuntu26.04.1_amd64.deb
```

已经安装用户目录版本时，用户组件仍优先于系统包；更新系统包不会自动更新用户目录的引擎。请在同一次更新中重新运行用户安装脚本，或移除用户组件与对应 systemd 配置后重启 IBus，恢复系统包版本。

## 配置 AI 预测

```bash
~/.local/bin/agent-ime --configure
```

交互填写自己的 OpenAI 兼容 API 地址、模型和密钥。配置文件 `~/.config/agent-ime/config.json` 权限为 `0600`，请勿加入 Git。HTTP 地址需要在配置时确认明文传输。

在 `~/.config/agent-ime/settings.ini` 中设置：

```ini
[prediction]
enabled=true
delay_ms=500
```

重启 IBus 后生效。预测会发送当前拼音、候选提示和近期上屏片段；密码等私密字段禁用 AI。完整数据范围与本地历史说明见主 README。

## 截图快捷键

激活输入法且编辑框聚焦时，Ctrl+Alt+P 打开交互截图，Ctrl+Alt+R 控制录屏。直接区域截图没有默认全局快捷键，可在 GNOME 设置中添加自定义绑定：

```bash
/home/你的用户名/.local/bin/agent-ime --region-screenshot
```

可自行绑定 F7。系统包安装则使用 `/usr/bin/agent-ime --region-screenshot`。本次未验证真实桌面上的区域截图、录屏授权及剪贴板交互，不能将单元测试通过视为完整功能验证。

## 验证结果与限制

2026-12-08 在上述环境验证：

| 检查 | 结果 |
| --- | --- |
| C 引擎编译、Debian 包构建 | 通过 |
| `make test` | 34 项通过 |
| `make test-correction` | 7 项通过 |
| `make test-engine` | 10 项通过，使用本地模拟 API |
| 连接实际 Wayland 显示的隔离拼音、纠错测试 | 2 项通过 |
| 实际用户会话注册及引擎切换 | 通过 |

Wayland 显示测试命令：

```bash
AGENT_IME_TEST_DISPLAY=1 /usr/bin/python3 -m unittest -v \
  test_engine.EngineTests.test_offline_candidates_and_prediction_disabled_by_default \
  test_engine.EngineTests.test_local_correction_candidates_selection_and_cancellation
```

测试要求当前会话能够连接 GTK 显示，且会话类型为 Wayland。原生候选界面的实际视觉位置、多显示器缩放、翻页鼠标点击与各应用输入框仍需人工回归；本次未运行 X11 专用的候选窗位置测试，也未验证其他 Ubuntu 版本。
