"""Exercise the real UI, HTTP client, storage and runner with a loopback API."""

import json
import os
from pathlib import Path
import pty
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

FIXTURE, RELEASE = map(Path, sys.argv[1:3])
KEY = "test-key-for-loopback"
MODELS = {
    "data": [
        {"id": "deepseek-flash", "name": "Flash"},
        {
            "id": "test-model",
            "name": "Custom",
            "effort": {"supported_levels": ["low", "max"], "default_level": "low"},
        },
    ]
}


def frame(delta, finish=None):
    value = {"choices": [{"delta": delta, "finish_reason": finish}]}
    return b"data: " + json.dumps(value, ensure_ascii=False).encode() + b"\r\n\r\n"


def reply(text="Complete"):
    return (
        b": heartbeat\n\n"
        + frame({"reasoning_content": "hidden reasoning"})
        + frame({"content": text})
        + frame({}, "stop")
        + b"data: [DONE]\n\n"
    )


def tool(cmd, root=False, invalid=False):
    args = json.dumps(dict(command=cmd, root=root))
    first = {
        "index": 0,
        "id": "id-123",
        "type": "function",
        "function": {"name": "run_command", "arguments": args[:9]},
    }
    last = {"index": 0, "function": {"arguments": args[9:]}}
    items = [last]
    if invalid:
        items.append(
            {
                "index": 1,
                "id": "id-2",
                "function": {"name": "run_command", "arguments": "{"},
            }
        )
    return (
        frame({"reasoning_content": "tool thinking"})
        + frame({"tool_calls": [first]})
        + frame({"tool_calls": items})
        + frame({}, "tool_calls")
        + b"data: [DONE]\n\n"
    )


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send(self, value):
        if self.headers.get("Authorization") != "Bearer " + KEY:
            value = 401
        if isinstance(value, int):
            self.send_error(value)
            return
        self.send_response(200)
        self.send_header(
            "Content-Type",
            "application/json" if self.command == "GET" else "text/event-stream",
        )
        self.end_headers()
        for pos in range(0, len(value), 13):
            try:
                self.wfile.write(value[pos : pos + 13])
            except (BrokenPipeError, ConnectionResetError):
                break

    def do_GET(self):
        self.send(self.server.models if self.path == "/models" else 404)

    def do_POST(self):
        self.server.calls.append(
            json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        )
        self.send(
            self.server.queue.pop(0)
            if self.path == "/chat/completions" and self.server.queue
            else 500
        )


class Session:
    def __init__(self, base, cwd, server):
        self.master, slave = pty.openpty()
        attrs = termios.tcgetattr(slave)
        attrs[3] &= ~termios.ECHO
        termios.tcsetattr(slave, termios.TCSANOW, attrs)
        self.proc = subprocess.Popen(
            [base / "CLISeek", str(server.server_port), base / "mock-sudo"],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            cwd=cwd,
            env={**os.environ, "NO_COLOR": "1"},
        )
        os.close(slave)
        self.data = b""
        self.expect("Select > ")

    def send(self, *lines):
        os.write(self.master, ("\n".join(lines) + "\n").encode())

    def expect(self, text, timeout=6):
        end = time.monotonic() + timeout
        while text.encode() not in self.data:
            remain = end - time.monotonic()
            if remain <= 0 or not select.select([self.master], [], [], remain)[0]:
                raise AssertionError((text, self.data[-1000:]))
            try:
                part = os.read(self.master, 65536)
            except OSError:
                part = b""
            if not part:
                raise AssertionError((self.proc.poll(), text, self.data[-1000:]))
            self.data += part
        pos = self.data.index(text.encode()) + len(text.encode())
        seen, self.data = self.data[:pos], self.data[pos:]
        return seen

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        os.close(self.master)


class Integration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cwd = Path(directory.name)
        self.base = self.cwd / "portable folder"
        self.base.mkdir()
        shutil.copy(FIXTURE, self.base / "CLISeek")
        (self.base / "apikey.conf").write_text("api_key=" + KEY + "\n")
        self.history = self.base / "ChatHistory"
        self.server.queue = []
        self.server.calls = []
        self.server.models = json.dumps(MODELS).encode()

    def session(self, *responses):
        self.server.queue = list(responses)
        s = Session(self.base, self.cwd, self.server)
        self.addCleanup(s.close)
        return s

    def test_first_run(self):
        (self.base / "apikey.conf").unlink()
        shutil.copy(RELEASE, self.base / "CLISeek")
        p = subprocess.run(
            [self.base / "CLISeek"],
            input="1\n0\n",
            text=True,
            capture_output=True,
            cwd=self.cwd,
            check=True,
        )
        self.assertIn("Set api_key", p.stdout)
        self.assertNotIn("\x1b", p.stdout)
        self.assertFalse((self.cwd / "ChatHistory").exists())
        self.assertEqual(self.history.stat().st_mode & 0o777, 0o700)
        self.assertEqual(
            (self.base / "rootpassword.conf").read_text(), "enable_sudo=false\n"
        )
        for path in self.base.glob("*.conf"):
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)

    def test_menu_and_history(self):
        s = self.session(reply("Hello 🌏\x1b[2J"), reply())
        s.send("3", "2", "4", "1", "1", "/multi", "one", "two", "/send")
        s.expect("Hello 🌏?[2J")
        s.expect("You > ")
        sent = self.server.calls[-1]
        self.assertEqual(sent["model"], "test-model")
        self.assertEqual(sent["thinking"]["type"], "disabled")
        self.assertNotIn("reasoning_effort", sent)
        self.assertNotIn("tools", sent)
        self.assertEqual(sent["messages"][0]["content"], "one\ntwo\n")
        (txt,) = self.history.glob("*.txt")
        self.assertNotIn("hidden reasoning", txt.read_text())
        self.assertEqual(txt.stat().st_mode & 0o777, 0o600)
        s.send("/menu", "2", "1", "3", "Renamed", "2", "1", "1")
        s.expect("Renamed")
        s.expect("Hello 🌏")
        s.send("2", "1", "2", "continue")
        s.expect("Complete")
        self.assertEqual(len(self.server.calls[-1]["messages"]), 3)
        s.send("/menu", "2", "1", "4", "y", "0")
        self.assertEqual(s.proc.wait(timeout=3), 0)
        self.assertFalse(list(self.history.iterdir()))

    def test_chat_and_commands_in_one_session(self):
        (self.base / "rootpassword.conf").write_text("enable_sudo=true\n")
        s = self.session(
            reply("Message received"),
            reply("Hello there"),
            reply("It prints text"),
            tool("echo 'Message Test'"),
            reply("Printed"),
        )
        s.send("4", "1", "5", "3", "AUTO", "/help", "Message Test")
        s.expect("Message received")
        s.send("  hELLo!  ")
        s.expect("Hello there")
        for request in self.server.calls:
            self.assertNotIn("tools", request)
            self.assertEqual(request["thinking"]["type"], "disabled")
        self.assertEqual(
            self.server.calls[0]["messages"][-1]["content"], "Message Test"
        )

        s.send("What does echo do?")
        s.expect("It prints text")
        s.send("Run echo 'Message Test' in Bash")
        output = s.expect("DeepSeek  Printed")
        self.assertIn(b"[USER]", output)
        self.assertIn(b"stdout\r\nMessage Test", output)
        self.assertEqual(output.count(b"DeepSeek"), 1)
        s.expect("You > ")
        self.assertEqual(len(self.server.calls), 5)
        for request in self.server.calls[-2:]:
            self.assertIn("tools", request)
            self.assertEqual(request["messages"][0]["role"], "system")
            self.assertEqual(sum(m["role"] == "system" for m in request["messages"]), 1)
        saved = json.loads(next(self.history.glob("*.json")).read_text())
        self.assertNotIn("system", [m["role"] for m in saved["messages"]])
        self.assertNotIn(
            "DeepSeek\n\nRequested command",
            next(self.history.glob("*.txt")).read_text(),
        )

    def test_unsolicited_tool_during_chat_is_rejected(self):
        s = self.session(tool("touch unexpected"), reply("Still chatting"))
        s.send("5", "3", "AUTO", "  TEST   message!  ")
        s.expect("Unexpected command request")
        self.assertFalse((self.cwd / "unexpected").exists())
        s.send("Hi")
        s.expect("Still chatting")
        self.assertEqual(len(self.server.calls), 2)

    def test_manual_deny_and_withhold(self):
        s = self.session(
            tool("touch denied"),
            reply("Denied"),
            tool("printf private"),
            reply("Withheld"),
        )
        s.send("1", "/commands", "2", "first")
        s.expect("Run this command?")
        s.send("n")
        s.expect("Denied")
        self.assertFalse((self.cwd / "denied").exists())
        s.send("second")
        s.expect("Run this command?")
        s.send("y")
        s.expect("private")
        s.expect("Save and share")
        s.send("n")
        s.expect("Withheld")
        s.expect("You > ")
        self.assertIn("withheld", self.server.calls[-1]["messages"][-1]["content"])
        self.assertNotIn(
            "stdout\nprivate", next(self.history.glob("*.txt")).read_text()
        )

    def test_auto_and_resume(self):
        cmd = "printf abc | tr a-z A-Z > result; cat result; printf warning >&2; exit 7"
        s = self.session(tool(cmd), reply(), reply("Resumed"))
        s.send("5", "3", "AUTO", "execute")
        s.expect("Complete")
        s.expect("You > ")
        self.assertEqual((self.cwd / "result").read_text(), "ABC")
        follow = self.server.calls[1]["messages"]
        self.assertEqual(follow[-2]["reasoning_content"], "tool thinking")
        self.assertEqual(follow[-1]["tool_call_id"], "id-123")
        self.assertEqual(follow[-1]["content"], "Exit 7\nstdout\nABC\nstderr\nwarning")
        s.send("/menu", "2", "1", "2")
        s.expect("Commands Disabled")
        s.send("/commands", "2", "again")
        s.expect("Resumed")
        self.assertEqual(
            self.server.calls[-1]["messages"][-2]["reasoning_content"],
            "hidden reasoning",
        )
        s.send("/new", "again")
        s.expect("HTTP 500")
        self.assertNotIn("tools", self.server.calls[-1])

    def test_invalid_and_interrupted(self):
        s = self.session(
            tool("touch rejected", invalid=True),
            tool("touch incomplete")[:-14],
            401,
            429,
            reply("Recovered"),
        )
        s.send("5", "3", "AUTO", "one", "two", "three", "four", "five")
        s.expect("Malformed command")
        s.expect("incomplete")
        s.expect("Invalid API key")
        s.expect("rate limit")
        s.expect("Recovered")
        self.assertFalse((self.cwd / "rejected").exists())
        self.assertFalse((self.cwd / "incomplete").exists())
        self.assertEqual(
            [m["role"] for m in self.server.calls[-1]["messages"]], ["system", "user"]
        )

    def test_no_sudo(self):
        s = self.session(tool("touch blocked", root=True), reply())
        s.send("5", "3", "AUTO", "go")
        s.expect("Sudo is disabled")
        s.expect("Complete")
        self.assertFalse((self.cwd / "blocked").exists())

    def test_fake_sudo(self):
        (self.base / "rootpassword.conf").write_text("enable_sudo=true\n")
        fake = self.base / "mock-sudo"
        fake.write_text(
            '#!/bin/sh\nprintf "Mock authentication > " >/dev/tty\nread -r ok </dev/tty\n[ "$ok" = "approve" ] || exit 1\nprintf "%s\\n" "$@" > sudo-argv\nshift 2\nexec "$@"\n'
        )
        fake.chmod(0o700)
        s = self.session(tool("printf simulated", root=True), reply())
        s.send("5", "3", "AUTO", "go")
        s.expect("[ROOT]")
        s.expect("Mock authentication > ")
        s.send("approve")
        s.expect("Complete")
        args = (self.cwd / "sudo-argv").read_text().splitlines()
        self.assertEqual(args[:3], ["-k", "--", "/usr/bin/timeout"])
        self.assertEqual(args[-1], "printf simulated")
        self.assertIn(
            "stdout\nsimulated", self.server.calls[-1]["messages"][-1]["content"]
        )

    def test_redaction_and_truncation(self):
        cmd = (
            "cat 'portable folder/apikey.conf'; head -c 70000 /dev/zero | tr '\\\\0' z"
        )
        s = self.session(tool(cmd), reply())
        s.send("5", "3", "AUTO", "run")
        data = s.expect("Complete")
        s.expect("You > ")
        self.assertNotIn(KEY.encode(), data)
        self.assertIn("[truncated]", self.server.calls[1]["messages"][-1]["content"])
        self.assertNotIn(KEY, json.dumps(self.server.calls))
        for file in self.history.iterdir():
            self.assertNotIn(KEY, file.read_text())

    def test_timeout_and_cancel(self):
        (self.base / "settings.conf").write_text("timeout_seconds=1\n")
        s = self.session(tool("sleep 10"), reply(), tool("sleep 8; touch bad"))
        s.send("5", "3", "AUTO", "first")
        s.expect("Exit 124")
        s.expect("Complete")
        s.send("second")
        s.expect("End of command")
        time.sleep(0.1)
        s.proc.send_signal(signal.SIGINT)
        s.expect("Cancelled.", timeout=2)
        self.assertFalse((self.cwd / "bad").exists())

    def test_limit(self):
        s = self.session(*([tool("true")] * 20), reply())
        s.send("5", "3", "AUTO", "start")
        s.expect("Command limit reached")
        s.expect("Complete")
        self.assertNotIn("tools", self.server.calls[-1])

    def test_reasoning_levels(self):
        s = self.session(reply("First answer"), reply("Next answer"))
        s.send("3", "2", "1", "question")
        s.expect("First answer")
        self.assertEqual(self.server.calls[-1]["reasoning_effort"], "low")
        s.send("/reasoning", "3", "follow up")
        s.expect("Next answer")
        self.assertEqual(self.server.calls[-1]["reasoning_effort"], "max")
        self.assertIn("reasoning=max", (self.base / "settings.conf").read_text())

    def test_only_explicit_tool_calls(self):
        s = self.session(
            reply("\x60\x60\x60bash\ntouch accidental\n\x60\x60\x60"),
            tool("touch unauthorized"),
        )
        s.send("1", "/commands", "3", "no", "first", "second")
        s.expect("Unexpected command request")
        self.assertNotIn("tools", self.server.calls[-1])
        self.assertFalse((self.cwd / "accidental").exists())
        self.assertFalse((self.cwd / "unauthorized").exists())

    def test_fallback_and_bad_json(self):
        self.server.models = 503
        s = self.session()
        (self.history / "20261219_120000.json").write_text("invalid")
        s.send("3", "0", "2", "1", "2")
        s.expect("DeepSeek V4 Pro")
        s.expect("(damaged)")
        s.expect("Select > ")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
