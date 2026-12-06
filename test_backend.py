import http.client
from io import BytesIO
import json
import os
from pathlib import Path
import stat
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import backend


class AdviceTests(unittest.TestCase):
    def setUp(self):
        self.settings = {
            "base_url": "http://example.invalid:8000/v1/",
            "model": "test-model",
            "api_key": "test-key",
            "allow_insecure_http": True,
        }
        self.addCleanup(patch.stopall)
        patch.dict(os.environ, {"AGENT_IME_API_KEY": ""}).start()
        http = patch("http.client.HTTPConnection").start()
        self.http = http
        self.connection = http.return_value
        self.connection.sock = None

    def set_http_response(self, status, body=b"", headers=""):
        response_data = (
            f"HTTP/1.1 {status}\r\n{headers}Content-Length: {len(body)}\r\n\r\n"
        ).encode("ascii") + body
        socket = SimpleNamespace(makefile=lambda *_: BytesIO(response_data))
        response = http.client.HTTPResponse(socket)
        response.begin()
        self.connection.getresponse.return_value = response

    def test_sends_only_explicit_question_and_returns_advice(self):
        body = json.dumps({"choices": [{"message": {
            "reasoning_content": "不应显示的推理文本",
            "content": "<think>内部推理</think>\n建议：先确认测试时间。\n可选回复：明天下午确认。",
        }}]}, ensure_ascii=False).encode("utf-8")
        self.set_http_response("200 OK", body)
        question = "要如何回复交付日期的问题？"
        self.assertEqual(
            backend.get_advice(question, self.settings),
            "建议：先确认测试时间。\n可选回复：明天下午确认。",
        )
        self.http.assert_called_once_with("example.invalid:8000", timeout=backend.TIMEOUT_SECONDS)
        method, path, payload, headers = self.connection.request.call_args.args
        self.assertEqual((method, path), ("POST", "/v1/chat/completions"))
        self.assertEqual(headers["Authorization"], "Bearer test-key")
        self.assertEqual(headers["Content-Type"], "application/json")
        request = json.loads(payload)
        self.assertEqual(request["model"], "test-model")
        self.assertFalse(request["stream"])
        self.assertEqual(request["messages"][-1], {"role": "user", "content": question})

    def test_auth_error_hides_server_body(self):
        self.set_http_response("401 Unauthorized", b"server body can contain secrets")
        with self.assertRaisesRegex(backend.AdviceError, "拒绝了 API 密钥") as error:
            backend.get_advice("test question", self.settings)
        self.assertNotIn("secrets", str(error.exception))

    def test_redirect_does_not_send_a_second_request(self):
        self.set_http_response("307 Temporary Redirect", headers="Location: http://redirect.invalid/\r\n")
        with self.assertRaisesRegex(backend.AdviceError, "重定向"):
            backend.get_advice("test question", self.settings)
        self.http.assert_called_once()

    def test_plain_http_requires_boolean_opt_in(self):
        self.settings["allow_insecure_http"] = "true"
        with self.assertRaisesRegex(backend.AdviceError, "配置 HTTP"):
            backend.get_advice("test question", self.settings)
        self.http.assert_not_called()

    def test_empty_input_never_calls_service(self):
        with self.assertRaisesRegex(backend.AdviceError, "请输入"):
            backend.get_advice("\n ", self.settings)
        self.http.assert_not_called()

    def test_requires_explicit_endpoint_and_model(self):
        with self.assertRaisesRegex(backend.AdviceError, "--configure 设置模型服务地址"):
            backend.get_advice("test question", {})
        del self.settings["model"]
        with self.assertRaisesRegex(backend.AdviceError, "--configure 设置模型名称"):
            backend.get_advice("test question", self.settings)
        self.http.assert_not_called()

    def test_json_content_parts(self):
        raw = b'{"choices":[{"message":{"content":[{"text":"one"},{"text":"two"}]}}]}'
        self.assertEqual(backend.parse_advice(raw), "one\ntwo")
        with self.assertRaisesRegex(backend.AdviceError, "可用的建议"):
            backend.parse_advice(b'{"choices":[]}')

    def test_config_keeps_key_private(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "agent-ime" / "config.json"
            self.assertEqual(backend.read_config(path), {})
            backend.write_config(path, self.settings)
            self.assertEqual(backend.read_config(path), self.settings)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)

    def test_first_time_configuration_saves_custom_service(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            with (
                patch.object(backend, "config_path", return_value=path),
                patch("sys.stdin.isatty", return_value=True),
                patch("builtins.input", side_effect=["https://api.example.com/v1", "example-model"]),
                patch("getpass.getpass", return_value="test-key"),
                patch("builtins.print"),
            ):
                backend.configure()
            self.assertEqual(backend.read_config(path), {
                "base_url": "https://api.example.com/v1",
                "model": "example-model",
                "api_key": "test-key",
                "allow_insecure_http": False,
            })

    def test_first_time_configuration_does_not_treat_example_as_default(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.json"
            with (
                patch.object(backend, "config_path", return_value=path),
                patch("sys.stdin.isatty", return_value=True),
                patch("builtins.input", return_value=""),
                patch("getpass.getpass") as get_key,
                self.assertRaisesRegex(backend.AdviceError, "设置模型服务地址"),
            ):
                backend.configure()
            get_key.assert_not_called()
            self.assertFalse(path.exists())

    def test_prediction_request_uses_explicit_pinyin_and_returns_short_candidates(self):
        payload = {"pinyin": "nihao", "candidates": ["你好", "拟好"], "context": ""}
        content = json.dumps(["你好呀", "你好，很高兴认识你！", "你好，今天过得怎么样？"],
                             ensure_ascii=False)
        body = json.dumps({"choices": [{"message": {"content": content}}]},
                          ensure_ascii=False).encode("utf-8")
        self.set_http_response("200 OK", body)
        self.assertEqual(backend.get_predictions(payload, self.settings), json.loads(content))
        method, path, request_body, _ = self.connection.request.call_args.args
        request = json.loads(request_body)
        self.assertEqual((method, path), ("POST", "/v1/chat/completions"))
        self.assertEqual(json.loads(request["messages"][-1]["content"]), payload)
        self.assertLessEqual(request["max_tokens"], 400)
        self.assertEqual(request["messages"][0]["content"], backend.PREDICTION_PROMPT)

    def test_prediction_filters_duplicates_control_characters_and_explanations(self):
        payload = {"pinyin": "nihao", "candidates": ["你好"], "context": ""}
        content = "```json\n" + json.dumps([
            "你好", "  你好呀  ", "你好呀", "推荐：你好呀", "一" * 41,
            "第一行\n第二行", "隐\u200b藏字符", 9, None, "你好吗", "你好啊", "第四项",
        ], ensure_ascii=False) + "\n```"
        with patch.object(backend, "chat_completion", return_value=content):
            self.assertEqual(backend.get_predictions(payload, self.settings),
                             ["你好呀", "你好吗", "你好啊"])

    def test_invalid_prediction_payload_never_calls_service(self):
        valid = {"pinyin": "nihao", "candidates": ["你好"], "context": ""}
        invalid = [
            None, [], {}, {**valid, "extra": "x"},
            {**valid, "pinyin": " "}, {**valid, "pinyin": 1},
            {**valid, "pinyin": "a" * 257}, {**valid, "pinyin": "ni\x00hao"},
            {**valid, "candidates": "你好"}, {**valid, "candidates": [None]},
            {**valid, "candidates": [""]}, {**valid, "candidates": ["你好"] * 11},
            {**valid, "context": "x" * 1001}, {**valid, "context": ["x"]},
            {**valid, "context": "hidden\u200btext"},
        ]
        for payload in invalid:
            with self.subTest(payload=payload), self.assertRaises(backend.AdviceError):
                backend.get_predictions(payload, self.settings)
        self.http.assert_not_called()

    def test_prediction_checks_total_utf8_payload_limit(self):
        payload = {"pinyin": "a", "candidates": ["𠮷" * 256] * 10,
                   "context": "𠮷" * 1000}
        with self.assertRaisesRegex(backend.AdviceError, "太长"):
            backend.get_predictions(payload, self.settings)
        self.http.assert_not_called()

    def test_prediction_rejects_free_prose_and_accepts_empty_array(self):
        payload = {"pinyin": "nihao", "candidates": [], "context": ""}
        for content in ["建议你输入你好。", '{"predictions": ["你好"]}']:
            with patch.object(backend, "chat_completion", return_value=content), \
                    self.assertRaisesRegex(backend.AdviceError, "有效的预测"):
                backend.get_predictions(payload, self.settings)
        with patch.object(backend, "chat_completion", return_value="[]"):
            self.assertEqual(backend.get_predictions(payload, self.settings), [])

    def test_prediction_cli_outputs_json_or_lines(self):
        payload = {"pinyin": "nihao", "candidates": ["你好"], "context": ""}
        for lines in [False, True]:
            output = BytesIO()
            argv = ["agent-ime", "--predict"] + (["--lines"] if lines else [])
            with (
                patch("sys.argv", argv),
                patch("sys.stdin", SimpleNamespace(buffer=BytesIO(json.dumps(payload).encode()))),
                patch("sys.stdout", SimpleNamespace(buffer=output)),
                patch.object(backend, "read_config", return_value=self.settings),
                patch.object(backend, "get_predictions", return_value=["你好呀", "你好吗"]) as predict,
                patch("signal.signal"), patch("signal.alarm"),
            ):
                self.assertEqual(backend.main(), 0)
            predict.assert_called_once_with(payload, self.settings)
            if lines:
                self.assertEqual(output.getvalue().decode(), "你好呀\n你好吗")
            else:
                self.assertEqual(json.loads(output.getvalue()), ["你好呀", "你好吗"])

    def test_invalid_prediction_json_cli_returns_short_error_without_network(self):
        errors = BytesIO()
        with (
            patch("sys.argv", ["agent-ime", "--predict"]),
            patch("sys.stdin", SimpleNamespace(buffer=BytesIO(b"{invalid"))),
            patch("sys.stderr", SimpleNamespace(buffer=errors)),
            patch.object(backend, "read_config", return_value=self.settings),
            patch("signal.signal"), patch("signal.alarm"),
        ):
            self.assertEqual(backend.main(), 1)
        self.assertIn("预测输入格式无效", errors.getvalue().decode())
        self.http.assert_not_called()


if __name__ == "__main__":
    unittest.main()
