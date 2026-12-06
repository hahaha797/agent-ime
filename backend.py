#!/usr/bin/python3
"""Read one question and return concise advice through a compatible chat API."""

import argparse
from contextlib import suppress
import getpass
from http.client import HTTPException
import json
import os
from pathlib import Path
import re
import signal
import sys
import tempfile
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit, urlunsplit
from urllib.request import (
    HTTPRedirectHandler,
    ProxyHandler,
    Request,
    build_opener,
)
import warnings


QUESTION_LIMIT = 12_000
RESPONSE_LIMIT = 128 * 1024
TIMEOUT_SECONDS = 15
SYSTEM_PROMPT = (
    "你是中文输入法里的建议助手。直接对用户当前的问题给出清楚、可执行的建议，"
    "简要说明理由。只有会影响建议的信息缺失时，才指出需要确认什么。"
    "如果用户正在考虑如何回复他人，在最后一行用“可选回复：”开头，写出可直接使用的回复。"
    "只输出中文纯文本，尽量控制在 160 个汉字左右，最多四行。"
)


class AdviceError(Exception):
    """A short message that can be shown in the input method."""


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def config_path():
    override = os.environ.get("AGENT_IME_CONFIG")
    if override:
        return Path(override).expanduser()
    config_home = os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config"
    return Path(config_home) / "agent-ime" / "config.json"


def read_config(path):
    try:
        with path.open("rb") as config_file:
            raw = config_file.read(16 * 1024 + 1)
        if len(raw) > 16 * 1024:
            raise AdviceError("配置文件超过允许的大小。")
        settings = json.loads(raw)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError, RecursionError):
        raise AdviceError("无法读取配置，请运行 agent-ime --configure。") from None
    if not isinstance(settings, dict):
        raise AdviceError("配置格式无效，请运行 agent-ime --configure。")
    return settings


def endpoint_for(base_url, allow_http):
    if base_url is None or base_url == "":
        raise AdviceError("请运行 agent-ime --configure 设置模型服务地址。")
    try:
        if not isinstance(base_url, str) or not base_url.isascii() or any(
            not 33 <= ord(char) <= 126 for char in base_url
        ):
            raise ValueError
        parts = urlsplit(base_url)
        if (
            parts.scheme not in ("https", "http")
            or not parts.hostname
            or parts.username is not None
            or parts.password is not None
            or parts.query
            or parts.fragment
        ):
            raise ValueError
        # Accessing port validates it, including explicit ports outside the valid range.
        if parts.port == 0:
            raise ValueError
    except ValueError:
        raise AdviceError("模型服务地址无效。") from None
    if parts.scheme == "http" and allow_http is not True:
        raise AdviceError("请运行 agent-ime --configure 配置 HTTP 连接。")
    path = parts.path.rstrip("/")
    if not path.endswith("/chat/completions"):
        path += "/chat/completions"
    return urlunsplit((parts.scheme, parts.netloc, path, "", ""))


def write_config(path, settings):
    temporary = None
    try:
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=path.parent, prefix=".config-", delete=False
        ) as config_file:
            temporary = Path(config_file.name)
            json.dump(settings, config_file, ensure_ascii=False, indent=2)
            config_file.write("\n")
            config_file.flush()
            os.fsync(config_file.fileno())
        temporary.replace(path)
    except OSError:
        raise AdviceError("无法保存配置文件。") from None
    finally:
        if temporary is not None:
            with suppress(OSError):
                temporary.unlink(missing_ok=True)


def require_model(model):
    if not isinstance(model, str) or not model.strip():
        raise AdviceError("请运行 agent-ime --configure 设置模型名称。")


def require_key(key):
    if not key:
        raise AdviceError("请运行 agent-ime --configure 设置 API 密钥。")
    if not isinstance(key, str) or not all(33 <= ord(char) <= 126 for char in key):
        raise AdviceError("API 密钥格式无效。")


def configure():
    if not sys.stdin.isatty():
        raise AdviceError("请在本机终端配置密钥。")
    path = config_path()
    try:
        settings = read_config(path)
    except AdviceError:
        print("现有配置无法读取，将重新配置。", file=sys.stderr)
        settings = {}
    base_url = settings.get("base_url")
    try:
        endpoint_for(base_url, True)
    except AdviceError:
        base_url = None
    url_prompt = (
        f"模型服务地址 [{base_url}] " if base_url else "模型服务地址（例如 https://api.example.com/v1） "
    )
    base_url = input(url_prompt).strip() or base_url
    endpoint = endpoint_for(base_url, True)
    model = settings.get("model")
    if not isinstance(model, str):
        model = None
    model_prompt = f"模型名称 [{model}] " if model else "模型名称 "
    model = input(model_prompt).strip() or model
    require_model(model)
    allow_http = urlsplit(endpoint).scheme == "http"
    if allow_http:
        answer = input("HTTP 会明文传输密钥和问题。继续使用此地址？ [y/N] ")
        if answer.strip().casefold() not in ("y", "yes", "是"):
            raise AdviceError("配置已取消，请重新选择服务地址。")
    old_key = settings.get("api_key")
    prompt = "API 密钥（回车保留已保存的密钥） " if old_key else "API 密钥 "
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            key = getpass.getpass(prompt).strip() or old_key
    except getpass.GetPassWarning:
        raise AdviceError("无法关闭密钥输入回显，请在本机终端配置。") from None
    require_key(key)
    settings.update(base_url=base_url, model=model, api_key=key, allow_insecure_http=allow_http)
    write_config(path, settings)
    print(f"配置已保存到 {path}")


def parse_advice(raw):
    try:
        choice = json.loads(raw)["choices"][0]
        content = choice["message"]["content"]
        if isinstance(content, list):
            content = "\n".join(
                item["text"] for item in content
                if isinstance(item, dict) and isinstance(item.get("text"), str)
            )
        if not isinstance(content, str):
            raise ValueError
    except (ValueError, KeyError, IndexError, TypeError, RecursionError):
        raise AdviceError("模型服务没有返回可用的建议。") from None
    content = re.sub(r"<think\b[^>]*>.*?(?:</think\s*>|$)", "", content, flags=re.I | re.S)
    content = content.replace("\r\n", "\n").replace("\r", "\n").replace("\t", " ")
    content = re.sub(r"[\x00-\x09\x0b-\x1f\x7f-\x9f\ud800-\udfff]", "", content).strip()
    if not content:
        raise AdviceError("模型服务返回了空建议，请重试。")
    return content


def get_advice(question, settings):
    question = question.strip()
    if not question:
        raise AdviceError("请输入一个问题。")
    endpoint = endpoint_for(settings.get("base_url"), settings.get("allow_insecure_http"))
    model = settings.get("model")
    require_model(model)
    key = os.environ.get("AGENT_IME_API_KEY") or settings.get("api_key")
    require_key(key)
    body = json.dumps({
        "model": model,
        "messages": [
            {"role": "system", "content": SYSTEM_PROMPT},
            {"role": "user", "content": question},
        ],
        "max_tokens": 1200,
        "stream": False,
    }, ensure_ascii=False).encode("utf-8")
    request = Request(endpoint, data=body, headers={
        "Authorization": f"Bearer {key}",
        "Content-Type": "application/json",
        "Accept": "application/json",
    }, method="POST")
    opener = build_opener(ProxyHandler({}), NoRedirect())
    try:
        with opener.open(request, timeout=TIMEOUT_SECONDS) as response:
            raw = response.read(RESPONSE_LIMIT + 1)
    except HTTPError as error:
        error.close()
        if error.code in (401, 403):
            raise AdviceError("模型服务拒绝了 API 密钥。") from None
        if error.code == 429:
            raise AdviceError("模型服务暂时限流，请稍后重试。") from None
        if 300 <= error.code < 400:
            raise AdviceError("模型服务返回重定向，请检查服务地址。") from None
        raise AdviceError(f"模型服务请求失败（HTTP {error.code}）。") from None
    except TimeoutError:
        raise AdviceError("模型服务响应超时。") from None
    except URLError as error:
        if isinstance(error.reason, TimeoutError):
            raise AdviceError("模型服务响应超时。") from None
        raise AdviceError("无法连接模型服务，请检查网络和服务地址。") from None
    except (OSError, ValueError, HTTPException):
        raise AdviceError("模型服务连接中断。") from None
    if len(raw) > RESPONSE_LIMIT:
        raise AdviceError("模型服务返回的内容过长。")
    return parse_advice(raw)


def timeout_handler(_signum, _frame):
    raise TimeoutError


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configure", action="store_true")
    args = parser.parse_args()
    try:
        if args.configure:
            configure()
        else:
            raw = sys.stdin.buffer.read(QUESTION_LIMIT + 1)
            if len(raw) > QUESTION_LIMIT:
                raise AdviceError("问题太长，请精简后重试。")
            settings = read_config(config_path())
            signal.signal(signal.SIGALRM, timeout_handler)
            signal.alarm(TIMEOUT_SECONDS)
            try:
                advice = get_advice(raw.decode("utf-8"), settings)
            finally:
                signal.alarm(0)
            sys.stdout.buffer.write(advice.encode("utf-8"))
    except (EOFError, KeyboardInterrupt):
        return 130
    except (AdviceError, TimeoutError, UnicodeError) as error:
        if isinstance(error, TimeoutError):
            message = "模型服务响应超时。"
        elif isinstance(error, UnicodeError):
            message = "问题包含无效的字符。"
        else:
            message = str(error)
        sys.stderr.buffer.write((message + "\n").encode("utf-8"))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
