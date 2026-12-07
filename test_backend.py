import http.client
from io import BytesIO
import json
import os
from pathlib import Path
import sqlite3
import stat
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import backend
import prediction_history


class AdviceTests(unittest.TestCase):
    def setUp(self):
        self.settings = {
            "base_url": "http://example.invalid:8000/v1/",
            "model": "test-model",
            "api_key": "test-key",
            "allow_insecure_http": True,
        }
        data_home = tempfile.TemporaryDirectory()
        self.addCleanup(data_home.cleanup)
        self.addCleanup(patch.stopall)
        patch.dict(os.environ, {"AGENT_IME_API_KEY": "", "XDG_DATA_HOME": data_home.name}).start()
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

    def test_prediction_accepts_long_pinyin_and_a_complete_long_candidate(self):
        pinyin = "womenjintianxuyaoquerenxiangmupaiqi" * 9
        text = "我们今天需要确认项目排期" * 9
        payload = {"pinyin": pinyin, "candidates": [], "context": ""}
        with patch.object(backend, "chat_completion", return_value=json.dumps([text])) as chat:
            self.assertEqual(backend.get_predictions(payload, self.settings), [text])
        self.assertGreater(len(pinyin), 256)
        self.assertGreater(len(text), 40)
        self.assertEqual(json.loads(chat.call_args.args[2]), payload)
        self.assertEqual(chat.call_args.args[3], 896)

        backend.learn_prediction({"pinyin": pinyin, "context": "", "text": text})
        self.assertEqual(prediction_history.best_matches(pinyin, ""), [text])

    def test_prediction_reports_empty_response_at_model_length_limit(self):
        body = b'{"choices":[{"finish_reason":"length","message":{"content":null}}]}'
        self.set_http_response("200 OK", body)
        with self.assertRaisesRegex(backend.AdviceError, "预测回复达到模型长度限制"):
            backend.get_predictions({"pinyin": "nihao", "candidates": [], "context": ""},
                                    self.settings)
        with self.assertRaisesRegex(backend.AdviceError, "没有返回可用的建议"):
            backend.parse_advice(body)

    def test_prediction_filters_duplicates_control_characters_and_explanations(self):
        payload = {"pinyin": "nihao", "candidates": ["你好"], "context": ""}
        content = "```json\n" + json.dumps([
            "你好", "  你好呀  ", "你好呀", "推荐：你好呀", "一" * (backend.PREDICTION_TEXT_LIMIT + 1),
            "第一行\n第二行", "隐\u200b藏字符", 9, None, "你好吗", "你好啊", "第四项",
        ], ensure_ascii=False) + "\n```"
        with patch.object(backend, "chat_completion", return_value=content) as chat:
            self.assertEqual(backend.get_predictions(payload, self.settings),
                             ["你好呀", "你好吗", "你好啊"])
        chat.assert_called_once()

    def test_prediction_retries_when_every_model_candidate_duplicates_rime(self):
        payload = {"pinyin": "nihao", "candidates": ["你好", "拟好"], "context": ""}
        with (
            patch.object(backend, "chat_completion", side_effect=[
                '["你好", " 拟好 "]', '["你好", "你好，很高兴认识你！"]',
            ]) as chat,
            patch.object(backend, "monotonic", side_effect=[100.0, 101.0]),
        ):
            self.assertEqual(backend.get_predictions(payload, self.settings), ["你好，很高兴认识你！"])
        first, second = chat.call_args_list
        self.assertEqual(first.args[1], backend.PREDICTION_PROMPT)
        self.assertEqual(second.args[1], backend.PREDICTION_RETRY_PROMPT)
        self.assertEqual(first.args[2], second.args[2])
        self.assertEqual(json.loads(second.args[2]), payload)
        self.assertEqual(second.kwargs["timeout"], backend.TIMEOUT_SECONDS - 1)

    def test_continuation_retries_when_model_only_echoes_context(self):
        payload = {"pinyin": "", "candidates": [], "context": "我们今天先讨论排期"}
        responses = ['["我们今天先讨论排期"]', '["，然后确认负责人。"]']
        with patch.object(backend, "chat_completion", side_effect=responses) as chat:
            self.assertEqual(backend.get_predictions(payload, self.settings), ["，然后确认负责人。"])
        self.assertEqual(chat.call_count, 2)
        self.assertEqual(json.loads(chat.call_args.args[2]), payload)

    def test_prediction_retry_can_leave_initial_valid_empty_result(self):
        payload = {"pinyin": "nihao", "candidates": [], "context": ""}
        for retry in ('[]', backend.AdviceError("模型服务暂时限流"), TimeoutError()):
            with (
                self.subTest(retry=retry),
                patch.object(backend, "chat_completion", side_effect=['[]', retry]) as chat,
            ):
                self.assertEqual(backend.get_predictions(payload, self.settings), [])
                self.assertEqual(chat.call_count, 2)

    def test_prediction_does_not_retry_without_enough_time(self):
        payload = {"pinyin": "nihao", "candidates": [], "context": ""}
        with (
            patch.object(backend, "chat_completion", return_value='[]') as chat,
            patch.object(backend, "monotonic", side_effect=[100.0, 112.0]),
        ):
            self.assertEqual(backend.get_predictions(payload, self.settings), [])
        chat.assert_called_once()

    def test_invalid_prediction_payload_never_calls_service(self):
        valid = {"pinyin": "nihao", "candidates": ["你好"], "context": ""}
        invalid = [
            None, [], {}, {**valid, "extra": "x"},
            {**valid, "pinyin": " "}, {**valid, "pinyin": 1},
            {**valid, "pinyin": "a" * (backend.PINYIN_INPUT_LIMIT + 1)},
            {**valid, "pinyin": "ni\x00hao"},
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
            predict.assert_called_once_with(payload)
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

    def test_continuation_strips_echoes_and_preserves_word_boundaries(self):
        payload = {"pinyin": "", "candidates": [], "context": "我们今天"}
        content = json.dumps(["我们今天", "我们今天去开会。", "今天要复盘。", "天气不错。"],
                             ensure_ascii=False)
        with patch.object(backend, "chat_completion", return_value=content) as chat:
            self.assertEqual(backend.get_predictions(payload, self.settings),
                             ["去开会。", "要复盘。", "天气不错。"])
        self.assertEqual(json.loads(chat.call_args.args[2]), payload)
        self.assertEqual(backend.continuation_only("现在", "现在就出发，通知大家"), "现在")

    def test_local_history_ranks_by_frequency_and_does_not_leave_device(self):
        for text, frequency in [("今天下午开会", 3), ("今天下班很晚", 1), ("今天", 5)]:
            for _ in range(frequency):
                backend.learn_prediction({"pinyin": "Jin'Tian",
                                          "context": "", "text": text})
        backend.learn_prediction({"pinyin": "nihao", "context": "", "text": "你好呀"})
        payload = {"pinyin": "jintian", "candidates": ["今天"], "context": ""}
        with patch.object(backend, "chat_completion", return_value='["今天下午开会", "今天见面"]') as chat:
            self.assertEqual(backend.get_predictions(payload, self.settings),
                             ["今天下午开会", "今天下班很晚", "今天见面"])
        self.assertEqual(json.loads(chat.call_args.args[2]), payload)
        path = prediction_history.database_path()
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        with sqlite3.connect(path) as database:
            frequency = database.execute("SELECT frequency FROM history WHERE text = ?",
                                         ("今天下午开会",)).fetchone()[0]
        self.assertEqual(frequency, 3)

    def test_continuation_uses_matching_vector_and_copes_with_provider_failure(self):
        backend.learn_prediction({"pinyin": "", "context": "今天下午准备开会讨论项目",
                                  "text": "，先确认排期"})
        backend.learn_prediction({"pinyin": "", "context": "晚上买了两斤西红柿",
                                  "text": "，顺便买了鸡蛋"})
        payload = {"pinyin": "", "candidates": [], "context": "明天下午准备开会讨论项目"}
        for error in (backend.AdviceError("本机离线"), TimeoutError()):
            with patch.object(backend, "chat_completion", side_effect=error):
                self.assertEqual(backend.get_predictions(payload, self.settings), ["，先确认排期"])

    def test_corrupt_history_does_not_disable_remote_predictions(self):
        path = prediction_history.database_path()
        path.parent.mkdir()
        path.write_bytes(b"not a SQLite database")
        path.chmod(0o600)
        payload = {"pinyin": "nihao", "candidates": [], "context": ""}
        with patch.object(backend, "chat_completion", return_value='["你好呀"]'):
            self.assertEqual(backend.get_predictions(payload, self.settings), ["你好呀"])

    def test_history_prunes_old_entries(self):
        with patch.object(prediction_history, "ENTRY_LIMIT", 2):
            for pinyin, text in [("nihao", "你好呀"), ("xiexie", "谢谢你"), ("zaijian", "下次见")]:
                backend.learn_prediction({"pinyin": pinyin, "context": "", "text": text})
            self.assertEqual(prediction_history.best_matches("nihao", ""), [])
            self.assertEqual(prediction_history.best_matches("zaijian", ""), ["下次见"])

    def test_learn_cli_is_local_and_invalid_input_creates_no_database(self):
        payload = {"pinyin": "nihao", "context": "", "text": "你好呀"}
        for data, code in (({**payload, "text": "坏\x00数据"}, 1), (payload, 0)):
            output = BytesIO()
            errors = BytesIO()
            with (
                patch("sys.argv", ["agent-ime", "--learn"]),
                patch("sys.stdin", SimpleNamespace(buffer=BytesIO(json.dumps(data).encode()))),
                patch("sys.stdout", SimpleNamespace(buffer=output)),
                patch("sys.stderr", SimpleNamespace(buffer=errors)),
                patch.object(backend, "read_config") as read_config,
                patch("signal.signal"), patch("signal.alarm"),
            ):
                self.assertEqual(backend.main(), code)
            read_config.assert_not_called()
            self.assertEqual(output.getvalue(), b"")
            self.assertEqual(prediction_history.database_path().exists(), code == 0)
        self.assertEqual(prediction_history.best_matches("nihao", ""), ["你好呀"])
        self.http.assert_not_called()


if __name__ == "__main__":
    unittest.main()
