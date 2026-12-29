# SPDX-License-Identifier: GPL-3.0-or-later
import unittest

from summarize_desktop_probe import summarize


class DesktopProbeTests(unittest.TestCase):
    def test_memory_roles_and_shared_error_counter(self):
        result = summarize("""macOS compat memory role=0 op=14 err=0 count=2
macOS compat memory role=6 op=1 err=0 count=64
macOS compat memory role=7 op=106 err=0 count=8
macOS compat memory role=7 op=8 err=14 count=1
macOS compat memory role=7 op=8 err=3 count=2
macOS compat memory role=7 op=8 err=3 count=4""".splitlines())
        self.assertEqual(result["memory"]["runningboardd.get_limits.error"],
                         {"sample_rows": 3, "counter_max": 4, "observed_errno": [3,14]})
        self.assertEqual(result["memory"]["runningboardd.priority_assertion.ok"]["counter_max"], 8)
        self.assertEqual(result["memory"]["launchd.priority_list.ok"]["counter_max"], 64)
        self.assertIn("other.elevate.ok", result["memory"])
        line = "macOS compat memory role=7 op=8 err=0 count=1"
        for bad in (line + " extra=1", line.replace("role=7", "role=8"),
                    line.replace("op=8", "op=9"), line.replace("err=0", "err=256"),
                    line.replace("count=1", "count=0"), line.replace("memory", "necp")):
            self.assertEqual(summarize([bad]), {})

    def test_only_fixed_numeric_samples(self):
        event = "macOS compat lookup role=3 service=11 stage=1 count=4"
        result = summarize([event, "IHarmony: [123] " + event, event.replace("count=4", "count=8")])
        self.assertEqual(result, {"lookup": {"safari.11.with_port": {"sample_rows": 3, "counter_max": 8}}})
        for bad in (event + " private", event + " extra=5", event.replace("role=3", "role=6"),
                    event.replace("11", "14"), event.replace("count=4", "count=0"),
                    event.replace("count=4", "count=4294967296"), event.replace("stage=1", "stage=01")):
            self.assertEqual(summarize([bad]), {})

    def test_decisions_and_service_outcomes(self):
        data = summarize("""macOS compat service role=1 service=1 stage=1 call=4 elapsedMs=562 count=2
macOS compat service role=1 service=1 stage=2 call=3 elapsedMs=27 count=1
macOS compat admission kind=3 decision=2 limit=198 inside=1 outside=310 exited=2 pending=1 capacity=2 crowded=1 throttle=0 count=4
macOS compat admission kind=3 decision=2 limit=198 inside=205 outside=310 exited=2 pending=1 capacity=2 crowded=1 throttle=0 count=8
macOS compat admission kind=1 decision=3 limit=202 inside=0 outside=0 exited=3 pending=0 capacity=3 crowded=0 throttle=0 count=1
macOS compat fileport used=108 peak=121 capacity=128 attempts=256 failures=4 errno=14
macOS compat fileport used=110 peak=129 capacity=128 attempts=257 failures=4 errno=0
macOS compat necp role=4 op=19 err=45 count=2
macOS compat delegated role=4 count=4""".splitlines())
        self.assertEqual(data["service"]["settings.1.reply"]["elapsed_ms_max"], 562)
        self.assertEqual(data["service"]["settings.1.abandoned"]["counter_max"], 1)
        self.assertEqual(data["admission"]["web.denied.inside"]["sample_rows"], 1)
        self.assertIn("app.task_failed.full", data["admission"])
        self.assertEqual(list(data["fileport"]), ["capacity_128.errno_14"])
        self.assertIn("networking.op_19.err_45", data["necp"])
        self.assertEqual(data["delegated"]["networking"]["counter_max"], 4)
