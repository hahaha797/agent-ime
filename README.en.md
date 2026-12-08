# Xiaodeng IME (小灯输入法)

[简体中文](README.md) · [Latest release: v0.1.9 for Ubuntu 22.04 amd64](https://github.com/hahaha797/agent-ime/releases/download/v0.1.9/agent-ime_0.1.9_amd64.deb) · [v0.1.9 release notes](https://github.com/hahaha797/agent-ime/releases/tag/v0.1.9)

Xiaodeng is a Chinese input method for Ubuntu. It uses IBus and Rime for offline Pinyin and local typo correction. It also offers optional AI text completion, on-demand writing advice, region screenshots you can paste as images, and screen recording.

**Tested on** Ubuntu 22.04.5 LTS · GNOME X11 · amd64

![Demonstration of Rime candidates, a typo correction, and the AI suggestion row](docs/candidates-correction.png)

## Quick start

Download the `.deb` above and install it from the directory where you saved it.

```bash
sudo apt install ./agent-ime_0.1.9_amd64.deb
```

In **Settings → Keyboard → Input Sources → Chinese (China)**, add **小灯输入法**, then switch to it with `Super+Space`. Use `Space` or a number key to choose a candidate. For example, typing `nihap` can offer `你好〔纠错〕` as a local correction.

| Action | Shortcut or command |
| --- | --- |
| Ask for writing advice | `Ctrl+Alt+J`, type a question, then press `Ctrl+Enter`. Press `Enter` to insert or `Esc` to cancel |
| Accept an AI completion | `Tab` or `Alt+1` for the top result, `Alt+2` or `Alt+3` for other results |
| Open the screenshot picker | `Ctrl+Alt+P` or `agent-ime --screenshot` |
| Select a screenshot region directly | `agent-ime --region-screenshot`. Optionally bind it to `F7` in GNOME |
| Start or stop recording | `Ctrl+Alt+R` or `agent-ime --record` |

Input-method shortcuts work while Xiaodeng is active and an editable field has focus. The commands also work from a terminal in the current GNOME session.

## Chinese and English modes (source build v0.1.10)

Tap either `Shift` key or press `Ctrl+Space` to switch modes. You can also click the input-mode entry in the IBus menu. The indicator shows `中` for Chinese and `EN` for English. Holding Shift with another key still types uppercase letters without switching modes.

English mode passes letters, numbers, punctuation, spaces, Tab, Enter, and application shortcuts directly to the app. Chinese candidates, correction, and automatic Chinese AI completion resume when you switch back to Chinese. If Pinyin is pending when you switch, it is inserted as typed. Explicit writing-advice and capture shortcuts remain available in English mode.

Chinese is the default startup mode. To start in English, add `[input]` with `mode=english` to `~/.config/agent-ime/settings.ini` and restart IBus. Set `mode=chinese` to restore the default. Build from source to use this version.

## Screenshots and recording

On GNOME X11, ordinary and region screenshots save PNG files in the `Agent IME` folder under your system Pictures directory and copy the image to the clipboard. Press `Ctrl+V` in an app that accepts pasted images. Pressing `Esc` cancels region selection and preserves the clipboard.

For a global `F7` shortcut, add a custom keyboard shortcut in GNOME Settings with the command `agent-ime --region-screenshot`. For a per-user install, use the absolute path to `~/.local/bin/agent-ime` if needed.

When starting a recording, choose a screen or window in the GNOME permission dialog. Run `agent-ime --record` again to stop. Recordings are saved as WebM in the `Agent IME` folder under your system Videos directory. Desktop notifications show the result.

## Optional AI

Run `agent-ime --configure` and enter your provider’s OpenAI-compatible base URL (for example, `https://api.example.com/v1`), model name, and API key. The key is entered without echo and the configuration is stored with mode `0600` in `~/.config/agent-ime/config.json`. The configuration command asks for confirmation when using unencrypted HTTP.

**AI completion is off by default.** To enable it, add the following to `~/.config/agent-ime/settings.ini` and restart IBus or sign in again.

```ini
[prediction]
enabled=true
delay_ms=500
```

Completion sends the current Pinyin, up to five Rime candidate hints, and recent committed text from the current input session to your configured provider. After you accept a completion, another one is requested so you can press `Tab` again. Writing advice sends the question you explicitly submit. AI and prediction history are disabled in password, PIN, private, and terminal fields.

With completion enabled, newly committed text can improve local candidate ranking. Its history database stays on the device at `~/.local/share/agent-ime/prediction-history.sqlite3` by default and respects `XDG_DATA_HOME`. To clear it, turn off completion, restart IBus, and remove the database and its `-journal` file if present.

## Build and support

See the [build and troubleshooting instructions](README.md#构建与排查) for Jammy dependencies, the `make deb` target, and the per-user installer. The CLI and package name are both `agent-ime`.

Bug reports and suggestions are welcome. Please include your Ubuntu version, session type, and steps to reproduce. [GitHub Issues](https://github.com/hahaha797/agent-ime/issues) · [Email 1205574483@qq.com](mailto:1205574483@qq.com)

Created by [hahaha797](https://github.com/hahaha797). Licensed under [GPL-3.0-or-later](LICENSE).

## Ubuntu 26.04 / Wayland

On Wayland, candidates use the native GNOME/IBus panel; X11 retains the GTK popup. See the [Ubuntu 26.04 / Wayland adaptation guide (Chinese)](docs/ubuntu-26.04-wayland.md) for installation, AI prediction, shortcuts, validation results, and limitations.
