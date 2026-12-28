#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
"""Check developer-message delivery and separate editable history against an isolated app-server."""

import argparse
import http.server
import json
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import patch

from qualify_async_question_persistence import Client, Provider


PREAMBLE = """CodexUI custom developer instructions

Only the most recent set of CodexUI custom developer instructions in this thread is active. Each set is complete and self-contained. All earlier sets are obsolete and must be disregarded in their entirety, including instructions that do not conflict with the current set.

An empty set means that no CodexUI custom developer instructions are active.

Current instructions

"""
CATEGORY = "codexui.developerInstructions"


class RecordingProvider(Provider):
    def respond(self, body):
        self.server.requests.put(json.loads(body))
        super().respond(body)


class DeveloperInstructions(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="instructions-", dir=args.build_dir)
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        home = self.root / "home"
        home.mkdir()
        self.enterContext(patch.dict(os.environ, {
            "PATH": os.environ["PATH"], "HOME": str(self.root), "TMPDIR": str(self.root), "LANG": "C.UTF-8",
        }, clear=True))

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RecordingProvider)
        self.server.requests = queue.Queue()
        self.addCleanup(self.server.server_close)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.shutdown)
        (home / "config.toml").write_text(
            'model = "mock-model"\nmodel_provider = "fixture"\napproval_policy = "never"\n'
            '[model_providers.fixture]\nname = "Offline fixture"\n'
            f'base_url = "http://127.0.0.1:{self.server.server_port}/v1"\nwire_api = "responses"\n'
            'request_max_retries = 0\nstream_max_retries = 0\n'
        )
        self.connect()

    def connect(self):
        self.client = Client(str(args.codex), self.root, subprocess.DEVNULL)
        self.addCleanup(self.client.process.stdout.close)
        self.addCleanup(self.client.stop)

    def turn(self, expected):
        turn_id = self.client.call("turn/start", {
            "threadId": self.thread, "input": [{"type": "text", "text": "Read probe.txt."}],
        })["turn"]["id"]
        result = self.client.wait(lambda m: m.get("method") == "turn/completed"
                                  and m["params"]["turn"]["id"] == turn_id)
        self.assertEqual(result["params"]["turn"]["status"], "completed")
        request = self.server.requests.get(timeout=5)
        instructions = [
            segment["text"] for item in request["input"] if item.get("role") == "developer"
            for segment in item["content"] if segment.get("text", "").startswith("CodexUI custom developer instructions")
        ]
        self.assertEqual(instructions, [PREAMBLE + text for text in expected])

    def save(self, revision, text, expected):
        result = self.client.call("thread/attachment/add", {
            "threadId": self.thread, "attachmentType": CATEGORY, "identityKey": str(revision), "payload": text,
        })
        self.assertEqual(result["outcome"], expected)
        return result["attachment"]

    def test_instruction_revisions(self):
        ban = "Do not read probe.txt."
        allow = "  Reading probe.txt is permitted.\n"
        self.thread = self.client.call("thread/start", {
            "cwd": str(self.root), "developerInstructions": PREAMBLE + ban,
        })["thread"]["id"]
        self.turn([ban])
        self.assertEqual(self.save(1, ban, "created")["payload"], ban)

        history = [ban]
        for revision, text in enumerate((allow, ""), start=2):
            self.client.call("thread/inject_items", {
                "threadId": self.thread,
                "items": [{"type": "message", "role": "developer",
                           "content": [{"type": "input_text", "text": PREAMBLE + text}]}],
            })
            saved = self.save(revision, text, "created")
            self.assertEqual(saved["payload"], text)
            self.assertEqual(self.save(revision, "conflicting edit", "existing"), saved)
            history.append(text)
            self.turn(history)

            self.client.stop()
            self.connect()
            page = self.client.call("thread/attachment/list", {"threadId": self.thread, "limit": 100})
            self.assertIsNone(page["nextCursor"])
            revisions = {item["identityKey"]: item["payload"] for item in page["data"]
                         if item["attachmentType"] == CATEGORY}
            self.assertEqual(revisions, {str(n): value for n, value in enumerate(history, start=1)})
            self.assertNotIn(self.thread, self.client.call("thread/loaded/list", {})["data"])

            result = self.client.call("thread/resume", {"threadId": self.thread, "excludeTurns": True})
            self.assertEqual(result["thread"]["id"], self.thread)
            self.turn(history)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--codex", required=True, type=Path)
    parser.add_argument("--build-dir", required=True, type=Path)
    args = parser.parse_args()
    args.codex = args.codex.resolve(strict=True)
    args.build_dir.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[__file__])
