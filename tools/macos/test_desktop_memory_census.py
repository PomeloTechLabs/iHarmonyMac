import unittest
from unittest.mock import patch

import desktop_memory_census as dm


def record(pid, name="App", owner=42, anon=32):
    return (f"Name:\t{name}\nPid:\t{pid}\nUid:\t{owner}\t{owner}\t{owner}\t{owner}\n"
            f"RssAnon:\t{anon} kB\nRssFile: 99 kB\nRssShmem: 101 kB\nVmPTE: 3 kB\nVmSwap: 4 kB\n")


def stat(pid, name="App", start=123, state="S"):
    return f"{pid} ({name}) {state} " + "0 " * 18 + f"{start} 0\n"


class DesktopMemoryCensus(unittest.TestCase):
    def test_watch_skips_partial_baseline_and_stops_at_reused_host(self):
        polls = 0

        def shell(command):
            nonlocal polls
            if command.startswith("pidof"):
                return "1"
            if command.startswith("ps "):
                return "1 42"
            polls += 1
            rows = record(1, anon=32+polls) + (record(2) if polls > 1 else "")
            return ("1 2\n" + rows + "STAT\n" + stat(1, start=124 if polls == 4 else 123)
                    + stat(2) + "INFO\nMemFree: 500 kB\n")

        with patch.object(dm.time, "sleep"):
            watch = dm.observe(shell, 30, 1)
            self.assertEqual(next(watch)["missing"], 1)
            self.assertTrue(next(watch)["baseline"])
            data = next(watch)
            self.assertEqual(data["sinceBaseline"]["stableDeltaKiB"], 1)
            self.assertNotIn("rows", data)
            with self.assertRaisesRegex(ValueError, "changed"):
                next(watch)

    def test_excludes_bad_or_foreign_status(self):
        status = (record(1) + record(2, owner=43) + record(3) + record(4)
                  + record(5).replace("RssFile", "VmPTE") + record(6))
        raw = stat(1) + stat(2) + stat(3, "changed") + stat(4, state="Z") + stat(5) + stat(6)
        rows = dm.parse(status, raw, "42", set("12345"))
        self.assertEqual(set(rows), {"1"})
        self.assertEqual(dm.totals(rows)["estimateKiB"], 39)

    def test_read_and_compare(self):
        def shell(command):
            self.assertIn("$3>0", command)
            return "1 2\n" + record(1) + record(2) + "STAT\n" + stat(1) + stat(2) + "INFO\nMemFree: 500 kB\n"

        first = dm.read(shell, "1", "42")
        self.assertEqual(first["hostKiB"], {"MemFree": 500})
        self.assertEqual(first["missing"], 0)
        with self.assertRaises(ValueError):
            dm.read(shell, "3", "42")
        with self.assertRaises(ValueError):
            dm.read(shell, "1", "4x")
        second = dict(missing=0, rows=dm.parse(record(1, anon=22)+record(2)+record(3),
                                              stat(1)+stat(2, start=200)+stat(3), "42", set("123")))
        diff = dm.compare(first, second)
        self.assertEqual(diff["added"]["counts"], {"App": 2})
        self.assertEqual(diff["removed"]["counts"], {"App": 1})
        self.assertEqual(diff["existingDeltaKiB"], {"App": -10})
        self.assertEqual(diff["deltaKiB"], 29)
        with self.assertRaises(ValueError):
            dm.compare(first, dict(second, missing=1))
