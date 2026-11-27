# SPDX-License-Identifier: Apache-2.0
"""Check attribution boundaries without opening a driver handle."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from summarize_open_attempt import summarize


class OpenEvidence(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.case = Path(temp.name)
        self.save("playback", {"win32_error": 71, "media_packets": 0})
        self.counts("before", 2, 2, 0)
        self.counts("final", 3, 3, 1)

    def save(self, name, record):
        (self.case / f"{name}.json").write_text(json.dumps(record), encoding="utf-8-sig")

    def counts(self, tag, sends, ends, fails):
        self.save(tag + "-diagnostics", {"diagnostics_abi": 1, "removed": False,
                  "events": {"open_send_attempts": sends,
                             "open_completions": ends, "open_failures": fails}})

    def detail(self, tag, seq, ntstatus=None, response=None):
        self.save(tag + "-open-diagnostics", {"open_diagnostics_abi": 1,
                  "completion_sequence": seq, "lower_ntstatus": ntstatus,
                  "negative_response": response})

    def test_old_report_has_no_retroactive_reason(self):
        result = summarize(self.case)
        self.assertEqual(result["attribution"], "detail_unavailable")
        self.assertIsNone(result["lower_ntstatus"])

    def test_observed_remote_rejection(self):
        self.detail("before", 2, 0)
        for reason in (2, 3, 4, None):
            with self.subTest(reason=reason):
                self.detail("final", 3, 0xC00000D0, reason)
                result = summarize(self.case)
                self.assertEqual(result["attribution"], "single_failed_open_in_window")
                self.assertEqual(result["lower_ntstatus"], "0xC00000D0")
                self.assertEqual(result["negative_response"], reason)

    def test_shifted_detail_window_with_matching_deltas(self):
        self.detail("before", 12, 0)
        self.detail("final", 13, 0xC00000D0, 2)
        result = summarize(self.case)
        self.assertEqual(result["attribution"], "no_unique_failed_open")
        self.assertIsNone(result["lower_ntstatus"])
        self.assertIsNone(result["negative_response"])

    def test_failed_open_requires_unsuccessful_lower_status(self):
        self.detail("before", 2, 0)
        for status in (0, 0x40000001):
            with self.subTest(status=status):
                self.detail("final", 3, status)
                with self.assertRaises(ValueError):
                    summarize(self.case)
        self.detail("final", 3, 0xC0000120)
        result = summarize(self.case)
        self.assertEqual(result["lower_ntstatus"], "0xC0000120")
        self.assertIsNone(result["negative_response"])

    def test_response_requires_known_rejection_status_and_reason(self):
        self.detail("before", 2, 0)
        for status, reason in ((0xC0000120, 2), (0xC00000D0, 0),
                               (0xC00000D0, 1), (0xC00000D0, 25)):
            with self.subTest(status=status, reason=reason):
                self.detail("final", 3, status, reason)
                with self.assertRaises(ValueError):
                    summarize(self.case)

    def test_stale_and_concurrent_records_are_not_attributed(self):
        self.detail("before", 2, 0)
        for seq, opened in ((2, 1), (4, 2), (3, 2)):
            with self.subTest(seq=seq, opened=opened):
                self.detail("final", seq, 0xC00000D0, 3)
                self.counts("final", 2 + opened, 2 + opened, 1)
                result = summarize(self.case)
                self.assertEqual(result["attribution"], "no_unique_failed_open")
                self.assertIsNone(result["negative_response"])

    def test_partial_capture_and_reset_are_rejected(self):
        self.detail("before", 2, 0)
        with self.assertRaises(ValueError):
            summarize(self.case)
        self.detail("final", 1, 0)
        with self.assertRaises(ValueError):
            summarize(self.case)
        self.detail("final", 3, 0)
        self.counts("final", 1, 1, 0)
        with self.assertRaises(ValueError):
            summarize(self.case)


if __name__ == "__main__":
    unittest.main()
