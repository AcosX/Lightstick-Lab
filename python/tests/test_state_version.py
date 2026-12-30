# SPDX-License-Identifier: GPL-3.0-only
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from lightstick_demo.cli import EXIT_STATE, main
from lightstick_demo.state import STATE_VERSION, StateError, StateStore, default_state


class StateVersionTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.store = StateStore(Path(directory.name))

    def test_invalid_or_newer_version_cannot_be_loaded_or_downgraded(self):
        for version in (None, "2", True, False, -1, 0, 2.5, [], {}, STATE_VERSION + 1):
            with self.subTest(version=version):
                state = {"version": version, "unknown": {"preserve": True}}
                original = json.dumps(state).encode()
                self.store.path.write_bytes(original)
                with self.assertRaises(StateError):
                    self.store.load_unlocked()
                with self.assertRaises(StateError):
                    self.store.save_unlocked(state)
                self.assertEqual(self.store.path.read_bytes(), original)

    def test_save_cannot_replace_existing_invalid_or_newer_version(self):
        for version in (None, True, 2.5, "2", STATE_VERSION + 1):
            with self.subTest(version=version):
                original = json.dumps({"version": version, "future": {"keep": True}}).encode()
                self.store.path.write_bytes(original)
                with self.assertRaises(StateError):
                    self.store.save_unlocked(default_state())
                self.assertEqual(self.store.path.read_bytes(), original)

    def test_save_keeps_explicit_repair_for_damaged_json(self):
        self.store.path.write_bytes(b"{damaged state")
        self.store.save_unlocked(default_state())
        self.assertEqual(self.store.load_unlocked(), default_state())

    def test_legacy_slots_and_current_plugin_state_keep_their_precedence(self):
        for metadata in ({}, {"version": 1}, {"version": STATE_VERSION}):
            with self.subTest(metadata=metadata):
                state = {**metadata, "d8_slots": [5] * 9}
                if metadata.get("version") == STATE_VERSION:
                    state["protocol_states"] = {"protocol_d8": {"slots": [9] * 9}}
                self.store.path.write_text(json.dumps(state))
                loaded = self.store.load_unlocked()
                self.assertEqual(loaded["version"], STATE_VERSION)
                self.assertEqual(loaded["d8_slots"], [9 if "protocol_states" in state else 5] * 9)
                self.store.save_unlocked(loaded)
                self.assertEqual(self.store.load_unlocked(), loaded)

    def test_cli_reports_state_error_before_discovery(self):
        original = b'{"version": "2"}'
        self.store.path.write_bytes(original)
        with (
            patch("lightstick_demo.cli.StateStore", return_value=self.store),
            patch("lightstick_demo.discovery.AutoDiscovery.connect") as connect,
            patch("sys.stdout", new_callable=io.StringIO) as stdout,
        ):
            code = main(["--zone", "A", "--rgb", "66CCFF", "--json"])
        self.assertEqual(code, EXIT_STATE)
        self.assertEqual(json.loads(stdout.getvalue())["error"]["code"], "state_error")
        connect.assert_not_called()
        self.assertEqual(self.store.path.read_bytes(), original)

    def test_cli_process_exits_with_state_error_code(self):
        root = Path(self.store.directory) / "cli-home"
        if os.name == "nt":
            state_directory = root / "LightstickLab"
            child_env = {"LOCALAPPDATA": str(root)}
        elif sys.platform == "darwin":
            state_directory = root / "Library" / "Application Support" / "LightstickLab"
            child_env = {"HOME": str(root)}
        else:
            state_directory = root / "lightstick-lab"
            child_env = {"XDG_STATE_HOME": str(root)}
        state_directory.mkdir(parents=True)
        original = b'{"version":99,"future":{"keep":true}}'
        state_path = state_directory / "state.json"
        state_path.write_bytes(original)
        script = Path(__file__).resolve().parents[1] / "cli_app.py"
        result = subprocess.run(
            [sys.executable, str(script), "--zone", "A", "--rgb", "66CCFF", "--json"],
            env=child_env,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, EXIT_STATE)
        self.assertEqual(json.loads(result.stdout)["error"]["code"], "state_error")
        self.assertEqual(state_path.read_bytes(), original)
