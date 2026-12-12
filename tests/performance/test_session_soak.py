"""Fast checks for the live-session sampler, with no running controller required."""

from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import session_soak


class SessionSoakTest(unittest.TestCase):
    def observe(self, rows, **options):
        summary = StringIO()
        with TemporaryDirectory() as folder, redirect_stdout(summary):
            output = Path(folder) / "samples.jsonl"
            with patch.object(session_soak, "read_metrics", side_effect=rows), \
                    patch.object(session_soak.time, "monotonic", side_effect=[0, 0, 0, 1, 1]), \
                    patch.object(session_soak.time, "sleep"):
                code = session_soak.sample("cli", 1, 1, output, **options)
            self.assertNotIn("private-id", output.read_text(encoding="utf-8"))
        return code, json.loads(summary.getvalue())

    def test_live_progress_and_stalls(self):
        row = dict(session_id="private-id", state="connected-focused", frames_published=10, reconnect_count=4)
        self.assertEqual(self.observe([[row], [dict(row, frames_published=11)]], require_progress=True)[0], 0)
        self.assertEqual(self.observe([[row], [row]], require_progress=True)[0], 1)
        self.assertEqual(self.observe([[row], [row]])[0], 0)
        self.assertEqual(self.observe([[row], []])[0], 1)
        self.assertEqual(self.observe([[row], [dict(row, state="offline")]], require_connected=True)[0], 1)
        self.assertEqual(self.observe([[row], [dict(row, reconnect_count=5)]], max_reconnects=0)[0], 1)

    def test_losing_just_one_session_counts_as_disconnected(self):
        first = dict(session_id="private-id", state="connected-background", reconnect_count=0)
        second = dict(first, session_id="private-id-2")
        code, summary = self.observe([[first, second], [second]], require_connected=True)
        self.assertEqual(code, 1)
        self.assertEqual(summary["disconnected_samples"], 1)


if __name__ == "__main__":
    unittest.main()
