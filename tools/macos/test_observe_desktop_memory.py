import unittest
from unittest.mock import patch

import observe_desktop_memory as desktop


def fake_shell(command):
    names = [".pomelotech.hsm", "Finder", "Dock", "WindowServer", "Activity Monito"]
    if command == "pidof " + desktop.BUNDLE:
        return "1"
    if command.startswith("ps "):
        return "\n".join(f"{i} 99 512 [{name}]" for i, name in enumerate(names, 1)) + (
            "\n6 51 1024 [Dock]\n7 99 0 [Finder]")
    if command.startswith("cat "):
        return "\n".join(f"{i} ({name}) S " + "0 " * 18 + "333 444"
                         for i, name in enumerate(names, 1) if f"/proc/{i}/stat" in command)
    raise AssertionError(command)


def dump_row(pid, pss, bundle=desktop.BUNDLE):
    return f"  {pid}  {pss}(  12 in SwapPss)     0  0   {bundle}\n"


class ObserveDesktopMemory(unittest.TestCase):
    def test_same_uid_resident_and_truncated_comm(self):
        tracked, group, stats = desktop.snapshot(fake_shell, ["Activity Monitor"])
        self.assertEqual(stats, {})
        self.assertEqual(tracked["Activity Monitor"], ("5", "333"))
        self.assertEqual(group, set("12345"))
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            desktop.snapshot(fake_shell, ["Activity Monitor", "Activity Monito"])
        with self.assertRaisesRegex(ValueError, "one live"):
            desktop.snapshot(fake_shell, ["Clock"])

    def test_reused_pid_and_missing_stat(self):
        with self.assertRaisesRegex(ValueError, "identities"):
            desktop.snapshot(lambda c: fake_shell(c).replace("S ", "Z "), ["Activity Monitor"])
        checks = desktop.observe(
            lambda c: fake_shell(c).replace("333", str(tick)), ["Activity Monitor"], 60, 1, False)
        tick = 10
        self.assertEqual(next(checks)["tracked"], 5)
        tick = 11
        with patch.object(desktop.time, "sleep"), self.assertRaisesRegex(ValueError, "restarted"):
            next(checks)

    def test_cpu_uses_device_ticks_and_excludes_child_time(self):
        # Only Activity Monitor changes. Child user and system time vary
        # independently of this process and must never be included.
        def shell(command):
            if command == "getconf CLK_TCK":
                return "250"
            if command.startswith("cat "):
                row = ("5 (Activity Monito) S " + "0 " * 10
                       + f"{user} {system} {user} {system} " + "0 " * 4 + "333 444")
                return fake_shell(command).rsplit("\n", 1)[0] + "\n" + row
            return fake_shell(command)

        user, system = 100, 60
        checks = desktop.observe(shell, ["Activity Monitor"], 60, 1, False, cpu=True)
        first = next(checks)
        self.assertEqual(set(first["trackedCpuSeconds"].values()), {0})
        self.assertNotIn("cpuTicks", first)
        with patch.object(desktop.time, "sleep"):
            user, system = 200, 85
            second = next(checks)
            self.assertEqual(second["trackedCpuSeconds"]["Activity Monitor"], 0.5)
            self.assertEqual(second["trackedCpuSeconds"]["host"], 0)
            user, system = 230, 105
            self.assertEqual(next(checks)["trackedCpuSeconds"]["Activity Monitor"], 0.7)
            user = 210
            with self.assertRaisesRegex(ValueError, "backwards"):
                next(checks)

    def test_cpu_fails_on_missing_frequency_or_bad_ticks(self):
        for frequency in ("", "0", "unknown"):
            with self.assertRaisesRegex(ValueError, "clock tick"):
                next(desktop.observe(lambda _: frequency, [], 0, 1, False, cpu=True))
        with self.assertRaisesRegex(ValueError, "CPU counters"):
            desktop.snapshot(lambda c: fake_shell(c).replace(" 0 ", " ? "), [], cpu=True)

    def test_faults_exclude_children_and_swap_is_a_current_reading(self):
        def shell(command):
            if command == "getconf CLK_TCK":
                return "100"
            if command.startswith("grep "):
                return "".join(f"Pid: {i}\nUid: 99\nRssAnon: 10 kB\nVmPTE: 1 kB\n"
                               f"VmSwap: {swap if i == 5 else 0} kB\n" for i in range(1, 6))
            if command.startswith("cat "):
                row = ("5 (Activity Monito) S " + "0 " * 6
                       + f"{minor} {minor} {major} {major} " + "0 " * 8 + "333 444")
                return fake_shell(command).rsplit("\n", 1)[0] + "\n" + row
            return fake_shell(command)

        minor, major, swap = 11, 4, 24
        checks = desktop.observe(shell, ["Activity Monitor"], 60, 1, False, True, True)
        first = next(checks)
        self.assertNotIn("faults", first)
        self.assertEqual(first["trackedMajorFaults"]["Activity Monitor"], 0)
        self.assertEqual(first["trackedSwapKiB"]["Activity Monitor"], 24)
        self.assertEqual(first["swappedTasks"], 1)
        with patch.object(desktop.time, "sleep"):
            minor, major, swap = 14, 6, 0
            second = next(checks)
            self.assertEqual(second["trackedMinorFaults"]["Activity Monitor"], 3)
            self.assertEqual(second["trackedMajorFaults"]["Activity Monitor"], 2)
            self.assertEqual(second["trackedSwapKiB"]["Activity Monitor"], 0)
            self.assertEqual(second["trackedCpuSeconds"]["Activity Monitor"], 0)
            self.assertEqual(second["swappedTasks"], 0)
            major = 5
            self.assertIsNone(next(checks)["trackedMajorFaults"]["Activity Monitor"])
            minor, major = 15, 9
            fourth = next(checks)
            self.assertIsNone(fourth["trackedMajorFaults"]["Activity Monitor"])
            self.assertEqual(fourth["trackedMajorFaults"]["Finder"], 0)
            self.assertEqual(fourth["trackedMinorFaults"]["Activity Monitor"], 4)
            self.assertEqual(fourth["missingStatus"], 0)
        minor = "?"
        with self.assertRaisesRegex(ValueError, "incomplete fault"):
            desktop.snapshot(shell, ["Activity Monitor"], True)

    def test_footprint_is_batched_and_excludes_reused_uid_and_partial_records(self):
        def shell(command):
            if command.startswith("grep "):
                self.assertEqual(command.count("/status"), 5)
                return ("".join(f"Pid:\t{i}\nUid:\t99\t99\t99\t99\nRssAnon:\t{i} kB\n"
                                "VmPTE:  2 kB\nVmSwap:  0 kB\n" for i in range(1, 5))
                        + "Pid: 5\nUid: 990\nRssAnon: 500 kB\nVmPTE: 3 kB\nVmSwap: 8 kB\n"
                        + "Pid: 5\nUid: 99\nRssAnon: 999 kB\nVmPTE: 2 kB\n")
            return fake_shell(command)

        sample, = desktop.observe(shell, [], 0, 1, False, True)
        self.assertEqual(sample["missingStatus"], 1)
        self.assertEqual(sample["anonKiB"], 10)
        self.assertEqual(sample["pageTablesKiB"], 8)
        self.assertEqual(sample["swapKiB"], 0)
        self.assertEqual(sample["trackedFootprintKiB"],
                         {"host": 3, "Finder": 4, "Dock": 5, "WindowServer": 6})
        with self.assertRaisesRegex(ValueError, "incomplete status"):
            desktop.snapshot(shell, ["Activity Monitor"], True)

    def test_no_double_count_and_report_coverage(self):
        data = (dump_row(1, 51200) * 2 + dump_row(2, 400, desktop.BUNDLE + ":worker")
                + dump_row(3, 1000, "unrelated") + dump_row(4, 2048, desktop.BUNDLE + "extra")
                + dump_row(9, 4096))
        tracked = {"host": ("1", "13"), "Finder": ("2", "15")}
        stats = desktop.group_memory(data, tracked, set("1234"), set("1235"))
        self.assertEqual(stats, {"sampled": 2, "missingStable": 1, "pssKiB": 51600,
                                 "trackedPssKiB": {"host": 51200, "Finder": 400}, "swapPssKiB": 24,
                                 "below50MiB": 1, "below50MiBPssKiB": 400})
        with self.assertRaisesRegex(ValueError, "incomplete"):
            desktop.group_memory(dump_row(1, 51200), tracked, set("12"), set("12"))

    def test_combined_readings_bracket_one_dump(self):
        dumps = 0
        def shell(command):
            nonlocal dumps
            if command.startswith("hidumper"):
                dumps += 1
                return dump_row(1, 100) + "".join(dump_row(i, 100) for i in range(1, 6))
            if command.startswith("grep "):
                return "".join(f"Pid: {i}\nUid: 99\nRssAnon: {10+dumps} kB\n"
                               "VmPTE: 2 kB\nVmSwap: 3 kB\n" for i in range(1, 6))
            return fake_shell(command)

        result, = desktop.observe(shell, [], 0, 1, True, True)
        self.assertEqual(dumps, 1)
        self.assertEqual((result["joined"], result["left"], result["missingStable"]), (0, 0, 0))
        self.assertEqual((result["pssKiB"], result["swapPssKiB"]), (500, 60))
        self.assertEqual((result["before"]["footprintKiB"], result["after"]["footprintKiB"]), (75, 80))
        self.assertNotIn("faults", result["before"])

    def test_combined_reports_turnover_and_missing_stable(self):
        dumped = False
        def shell(command):
            nonlocal dumped
            if command.startswith("hidumper"):
                dumped = True
                return "".join(dump_row(i, 100) for i in range(1, 6))
            if command.startswith("grep "):
                return "".join(f"Pid: {i}\nUid: 99\nRssAnon: 4 kB\n"
                               "VmPTE: 1 kB\nVmSwap: 0 kB\n" for i in range(1, 9))
            if command.startswith("ps "):
                return fake_shell(command).replace("5 99", "8 99" if dumped else "5 99") + "\n9 99 60 X"
            return fake_shell(command)

        result, = desktop.observe(shell, [], 0, 1, True, True)
        self.assertEqual((result["joined"], result["left"], result["missingStable"]), (1, 1, 1))
        self.assertEqual((result["before"]["missingStatus"], result["after"]["missingStatus"]), (1, 1))

    def test_fail_on_restart_during_dump(self):
        def shell(command):
            nonlocal dumped
            if command.startswith("hidumper"):
                dumped = True
                return ""
            return fake_shell(command).replace("333", "444" if dumped else "333")

        dumped = False
        with self.assertRaisesRegex(ValueError, "changed during"):
            list(desktop.observe(shell, ["Activity Monitor"], 0, 45, True))


if __name__ == "__main__":
    unittest.main()
