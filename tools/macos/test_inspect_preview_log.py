import json
import unittest
from io import BytesIO
from types import SimpleNamespace
from zipfile import ZipFile

from inspect_preview_log import BOTH, LIMIT, host_events, inspect, native_crashes, rotated_session, summarize


class Archive(BytesIO):
    def stat(self):
        return SimpleNamespace(st_size=len(self.getvalue()))


class PreviewLogTests(unittest.TestCase):
    def test_x90_tier_requires_a_runtime_event(self):
        first, second, third = summarize("""1 launch requested
2 mono=2 guest ram tier totalMiB=31250 ceilingMiB=8704 extraSlots=64
3 mono=3 guest ram tier totalMiB=31250 ceilingMiB=5120 extraSlots=0 private
4 mono=4 guest launch deferred page=1 live=278 measured=278 KiB=8800000 pendingKiB=0 spareMiB=0
5 mono=5 guest launch deferred page=1 live=279 measured=279 KiB=8800000 pendingKiB=0 spareMiB=0
6 mono=6 guest budget gap pid=4 host=22 code=2 missing=209
7 launch requested
8 mono=7 guest ram tier totalMiB=16384 ceilingMiB=5120 extraSlots=0
9 launch requested
10 system memory totalKiB availableKiB freeKiB 32000000 15000000 6400000""".splitlines())
        self.assertEqual(first["guest_ram_tier"], dict(total_mib=31250, ceiling_mib=8704, extra_slots=64))
        self.assertEqual([s["live"] for s in first["deferred_launch_samples"]], [278])
        self.assertEqual(first["last_budget_gap"]["missing"], 209)
        self.assertEqual(second["guest_ram_tier"], dict(total_mib=16384, ceiling_mib=5120, extra_slots=0))
        self.assertNotIn("guest_ram_tier", third)
        self.assertEqual(third["system_total_kib"], 32000000)

    def test_overflow_starts_require_a_valid_slot_and_success_event(self):
        event = "2 mono=12 guest overflow pid=70 slot=214 fork=0"
        first, second = summarize(["1 launch requested"] + [event] * 20 + [
            "3 mono=13 guest overflow pid=71 slot=277 fork=1",
            event.replace("214", "213"), event.replace("214", "278"),
            event.replace("fork=0", "fork=2"), event.replace("pid=70", "pid=1"), event + " private",
            "4 launch requested", event, "5 mono=14 child start pid=42"])
        self.assertEqual(len(first["overflow_starts"]), 16)
        self.assertEqual(first["overflow_starts"][-2], dict(mono_ms=12, guest_pid=70, slot=214, fork=False))
        self.assertEqual(first["overflow_starts"][-1], dict(mono_ms=13, guest_pid=71, slot=277, fork=True))
        self.assertNotIn("overflow_starts", second)

    def test_library_matches_are_bounded_and_scoped_to_the_child(self):
        sample = "2 mono=12 guest library pid=266 stage=3 sizeKiB=181216 sameKiB=181204"
        first, second = summarize(["1 launch requested"] + [sample] * 20 + [
            sample.replace("181204", "181220"), sample.replace("181204", "181205"),
            sample.replace("stage=3", "stage=2"), sample + " private",
            "3 launch requested", sample, "4 mono=14 child start pid=42"])
        self.assertEqual(len(first["library_page_samples"]), 16)
        self.assertEqual(first["library_page_samples"][-1],
                         dict(mono_ms=12, guest_pid=266, size_kib=181216, same_kib=181204))
        self.assertNotIn("library_page_samples", second)

    def test_pending_worker_deferral_before_crowded_threshold(self):
        event = "guest launch deferred page=1 live=176 measured=176 KiB=4194304 pendingKiB=921600 spareMiB=640"
        run, = summarize(["1 launch requested", "2 mono=1 " + event,
                          "3 mono=2 " + event.replace("921600", "0"),
                          "4 mono=3 " + event.replace("4194304", "4194303")])
        self.assertEqual([s["mono_ms"] for s in run["deferred_launch_samples"]], [1])

    def test_socket_retry_metadata(self):
        first, second = summarize("""1 launch requested
2 mono=8 guest socket demand=6 resumed=0 vacancies=2 pendingKiB=70000 slotOk=0
3 mono=9 guest socket demand=4 resumed=1 vacancies=4 pendingKiB=0 slotOk=1
4 mono=10 guest socket demand=0 resumed=1 vacancies=2 pendingKiB=0 slotOk=1
5 mono=11 guest socket demand=4 resumed=1 vacancies=160 pendingKiB=0 slotOk=1
6 mono=12 guest socket demand=4 resumed=1 vacancies=4 pendingKiB=0 slotOk=1 extra
7 launch requested""".splitlines())
        a, b = first["socket_demand_samples"]
        self.assertEqual(a["pending_kib"], 70000)
        self.assertTrue(b["resumed"] and b["slot_granted"])
        self.assertNotIn("socket_demand_samples", second)

    def test_app_trace_is_bounded_and_preserves_concurrent_fault_order(self):
        events = """1 mono=42 guest site pid=317 tid=53 signal=11 code=1 text=1 word=101 caller=2 callWord=57 addrClass=3 primary=1
2 mono=42 guest fault component=com.apple.WebKit.GPU pid=317 signal=11 code=1
3 mono=43 guest fault component=com.apple.WebKit.GPU pid=317 signal=11 code=1
4 mono=57 guest exit component=com.apple.WebKit.GPU pid=317 status=11
5 mono=72 guest exec component=com.apple.WebKit.GPU
6 mono=98 guest exit component=WeChatAppExGPU pid=318 status=4
7 mono=99 guest fault component=WeChatAppExHelper pid=320 signal=11 code=1
7 mono=99 guest fault component=WeChatAppExHelper pid=320 signal=11 code=1 /private/path
7 mono=99 guest fault component=WeChatAppExHelper.more pid=320 signal=11 code=1
7 mono=99 guest fault component=WeChatAppExHelper pid=320 status=4
7 mono=99 guest site pid=317 tid=53 signal=11 code=1 text=0 word=11 caller=2 callWord=57
7 mono=99 guest site pid=317 tid=53 signal=11 code=1 text=1 word=2147483648 caller=2 callWord=57
7 mono=99 guest site pid=317 tid=53 signal=11 code=1 text=1 word=101 caller=2 callWord=57 addrClass=9 primary=1""".splitlines()
        first, second = summarize(["0 launch requested", *events, "100 launch requested"])
        timeline = first["guest_worker_events"]
        self.assertEqual([e["mono_ms"] for e in timeline], [42,42,43,57,72,98,99])
        self.assertEqual(timeline[0]["call_word"], 57)
        self.assertEqual(timeline[0]["addr_class"], "wr_cache")
        self.assertTrue(timeline[0]["primary"])
        self.assertEqual(timeline[3]["wait_status"], 11)
        self.assertNotIn("guest_pid", timeline[4])
        self.assertNotIn("guest_worker_events", second)
        self.assertNotIn("private", str(timeline))
        self.assertEqual(first["process_outcomes"]["com.apple.WebKit.GPU"], {"guest_signal_11": 1})
        self.assertEqual(first["process_outcomes"]["WeChatAppExGPU"], {"guest_signal_4": 1})
        tail = rotated_session(["0 session running=1 pid=4183 exit=0 stage=4 gpu=ready direct=1 frame=1 "
                                "elapsedSec=37 rssKiB=100 presents=2", *events])
        self.assertEqual(tail["guest_worker_events"], timeline)
        full, = summarize(["0 launch requested", *(events * 10)])
        self.assertEqual(len(full["guest_worker_events"]), 48)

    def test_worker_fault_counts_survive_exec_history_eviction(self):
        page = "com.apple.WebKit.WebContent"
        gpu = "com.apple.WebKit.GPU"
        fault = f"2 mono=12 guest fault component={page} pid=266 signal=5 code=1"
        events = [fault, fault.replace("266", "275"), fault + " /private/path",
                  fault.replace("pid=266", "pid=1"), fault.replace("code=1", "code=256"),
                  fault.replace("signal=5", "signal=65"), fault.replace(page, page + ".extra"),
                  fault.replace(page, gpu).replace("signal=5", "signal=11"),
                  f"3 mono=13 guest exit component={page} pid=266 status=5",
                  *[f"4 mono=14 guest exec component={page}"] * 80]
        first, second = summarize(["1 launch requested", *events, "5 launch requested"])
        tail = rotated_session(["1 session running=1 pid=57538 exit=0 stage=4 gpu=ready direct=0 frame=1 "
                                "elapsedSec=76 rssKiB=447784 presents=0", *events])
        for run in (first, tail):
            self.assertEqual(len(run["guest_worker_events"]), 48)
            self.assertTrue(all(e["action"] == "exec" for e in run["guest_worker_events"]))
            self.assertEqual(run["guest_worker_fault_reports"],
                             {page: {"signal_5": 2}, gpu: {"signal_11": 1}})
        self.assertNotIn("guest_worker_fault_reports", second)

    def test_queued_agent_binding_samples(self):
        line = "2 mono=11 guest queued agent kind=4 work=1 ageMs=192901 slotOk=1 KiB=3660928 pendingKiB=0"
        invalid = [line + " extra", line.replace("kind=4", "kind=7"), line.replace("work=1", "work=2"),
                   line.replace("192901", "3600001"), line.replace("3660928", "2147483648")]
        a, b, c = summarize(["1 launch requested", line, *invalid, "3 launch requested",
                             *([line] * 40), "4 launch requested", line, "5 mono=12 child start pid=2"])
        event, = a["queued_agent_samples"]
        self.assertEqual(event, dict(mono_ms=11, service="calaccessd", work_pending=True,
                                     binding_age_ms=192901, slot_granted=True, estimated_kib=3660928,
                                     reserved_growth_kib=0))
        self.assertEqual(len(b["queued_agent_samples"]), 32)
        self.assertNotIn("queued_agent_samples", c)
        loaded = line + " loadedMiB=48"
        run, = summarize(["1 launch requested", loaded, loaded.replace("work=1", "work=0"),
                          loaded.replace("slotOk=1", "slotOk=0"), line + " loadedMiB=65"])
        sample, = run["queued_agent_samples"]
        self.assertEqual(sample["loaded_window_mib"], 48)

    def test_deferred_launch_and_family_review(self):
        events = """2 mono=12 guest launch deferred page=0 live=188 measured=188 KiB=5801300 pendingKiB=0 spareMiB=433
3 mono=13 guest launch deferred page=1 live=188 measured=189 KiB=5801300 pendingKiB=0 spareMiB=433
3 mono=13 guest launch deferred page=1 live=176 measured=176 KiB=5191036 pendingKiB=0 spareMiB=640
3 mono=13 guest launch deferred page=0 live=183 measured=183 KiB=5191036 pendingKiB=0 spareMiB=640
3 mono=13 guest launch deferred page=1 live=175 measured=175 KiB=5191036 pendingKiB=0 spareMiB=640
4 mono=14 guest family budget slotOk=1 focused=1 uiRoom=1 KiB=5053588 pendingKiB=78976 paired=1
5 mono=15 guest family budget slotOk=0 focused=1 uiRoom=1 KiB=5053588 pendingKiB=78976 paired=1
6 mono=16 guest family budget slotOk=1 focused=1 uiRoom=1 KiB=5053588 pendingKiB=78976 paired=0 private""".splitlines()
        first, second = summarize(["1 launch requested", *events, "7 launch requested", *(events*20)])
        self.assertEqual([e["mono_ms"] for e in first["deferred_launch_samples"]], [12, 13])
        self.assertEqual([e["paired"] for e in first["family_budget_samples"]], [True])
        self.assertEqual(len(second["family_budget_samples"]), 16)
        self.assertEqual(len(second["deferred_launch_samples"]), 16)

    def test_cache_trim_and_short_window_hold(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest cache trim active=1 paced=0 live=168 measured=168 privateMiB=3598 pendingMiB=0 availMiB=5949 freeMiB=465 volatileKiB=608
3 mono=2 guest cache trim active=0 paced=1 live=168 measured=168 privateMiB=3598 pendingMiB=0 availMiB=5949 freeMiB=465 volatileKiB=608
4 mono=3 guest launch deferred page=0 live=167 measured=167 KiB=3702280 pendingKiB=60000 spareMiB=640 paced=1
5 mono=4 guest launch deferred page=0 live=167 measured=120 KiB=3702280 pendingKiB=60000 spareMiB=640 paced=1
6 launch requested""".splitlines())
        self.assertEqual([s["volatile_advised_kib"] for s in first["cache_trim_samples"]], [608])
        self.assertEqual([s["paced"] for s in first["deferred_launch_samples"]], [True])
        self.assertNotIn("cache_trim_samples", second)

    def test_idle_pageout_per_session_and_rotated_log(self):
        events = [
            "1 mono=11 guest idle pageout requested=1 enabled=1",
            "2 mono=12 guest idle checks samples=100000000 idle=8 allowed=6 drained=4 resident=3",
            "3 mono=13 guest idle paging open=0 attempts=10000000 acceptedKiB=640000000 failed=0 slow=1",
        ]
        active, blocked, off = summarize(["0 launch requested", *events, "4 launch requested",
                                          "5 mono=15 guest idle pageout requested=1 enabled=0",
                                          "6 launch requested", "7 mono=17 guest idle pageout requested=0 enabled=0"])
        tail = rotated_session(["0 session running=1 pid=41 exit=0 stage=4 gpu=ready direct=1 frame=1 "
                                "elapsedSec=37 rssKiB=100 presents=2", *events])
        for run in (active, tail):
            self.assertTrue(run["idle_pageout_requested"] and run["idle_pageout_enabled"])
            self.assertEqual(run["idle_check_samples"], [
                dict(mono_ms=12, samples=100000000, idle=8, allowed=6, drained=4, resident=3)])
            self.assertEqual(run["idle_paging_samples"], [
                dict(mono_ms=13, open=False, attempts=10000000, accepted_hint_kib=640000000, failed=0, slow=1)])
        self.assertTrue(blocked["idle_pageout_requested"])
        self.assertFalse(off["idle_pageout_requested"])
        for run in (blocked, off):
            self.assertFalse(run["idle_pageout_enabled"])
            self.assertNotIn("idle_check_samples", run)
            self.assertNotIn("idle_paging_samples", run)

    def test_idle_pageout_bounded_and_reset_on_child_start(self):
        lines = ["0 launch requested", "1 mono=1 guest idle pageout requested=1 enabled=1"]
        for i in range(33):
            lines.extend([f"2 mono={i+1} guest idle checks samples={i} idle=0 allowed=0 drained=0 resident=0",
                          f"3 mono={i+1} guest idle paging open=1 attempts={i} acceptedKiB=0 failed={i} slow=0"])
        run, = summarize(lines)
        for key in ("idle_check_samples", "idle_paging_samples"):
            self.assertEqual([s["mono_ms"] for s in run[key]], list(range(2, 34)))
        reset, = summarize([*lines, "4 mono=34 child start pid=41"])
        self.assertFalse(any(key.startswith("idle_") for key in reset))

    def test_idle_pageout_rejects_inconsistent_counts_and_extra_fields(self):
        invalid = [
            "pageout requested=0 enabled=1", "pageout requested=1 enabled=1 extra",
            "checks samples=100000001 idle=0 allowed=0 drained=0 resident=0",
            "checks samples=1 idle=2 allowed=0 drained=0 resident=0",
            "checks samples=2 idle=1 allowed=2 drained=0 resident=0",
            "checks samples=2 idle=2 allowed=1 drained=2 resident=0",
            "checks samples=2 idle=2 allowed=2 drained=1 resident=2",
            "checks samples=2 idle=2 allowed=2 drained=1 resident=1 extra",
            "paging open=2 attempts=1 acceptedKiB=0 failed=0 slow=0",
            "paging open=1 attempts=10000001 acceptedKiB=0 failed=0 slow=0",
            "paging open=1 attempts=1 acceptedKiB=0 failed=2 slow=0",
            "paging open=1 attempts=1 acceptedKiB=0 failed=1 slow=1",
            "paging open=1 attempts=2 acceptedKiB=65 failed=1 slow=0",
            "paging open=1 attempts=02 acceptedKiB=64 failed=1 slow=0",
            "paging open=1 attempts=2 acceptedKiB=-1 failed=1 slow=0",
            "paging open=1 attempts=2 acceptedKiB=64 failed=1 slow=0 extra",
        ]
        run, = summarize(["0 launch requested"] + ["1 mono=1 guest idle " + text for text in invalid])
        self.assertFalse(any(key.startswith("idle_") for key in run))

    def test_cache_pressure_counts_bound_unique_observations(self):
        first, next_run = summarize("""1 launch requested
2 mono=1 guest resident samples fresh=71 reused=16 missing=7 notices=3
3 mono=2 guest resident samples fresh=70 reused=409 missing=2 notices=1
4 mono=3 guest resident samples fresh=70 reused=4 missing=2 notices=71
5 mono=4 guest resident samples fresh=7 reused=1 missing=1 notices=1 extra
6 launch requested""".splitlines())
        self.assertEqual(first["cache_pressure_samples"], [dict(fresh=71, reused=16, missing=7, notices=3)])
        self.assertNotIn("cache_pressure_samples", next_run)

    def test_compat_selection_and_pixelmaps_are_per_launch(self):
        first, rejected, normal = summarize("""1 launch requested
2 launch compatibility 1
3 mono=1 gpu boot compat=1 small=1 readback=1
4 mono=2 compat login armed
5 boot readbacks 4
6 boot readbacks 17
7 boot readbacks 24 /private
8 launch requested
9 launch compatibility 0
10 mono=3 gpu display restart required
11 host started previous other
12 launch requested
13 mono=4 gpu boot compat=0 small=0 readback=0
14 mono=5 first login finder""".splitlines())
        self.assertTrue(first["compat_requested"] and first["compat_login_recovery"])
        self.assertNotIn("first_login", first)
        self.assertEqual(first["boot_display"], dict(compatibility=True, width=1536, readback=True))
        self.assertEqual(first["boot_readbacks"], 17)
        self.assertFalse(rejected["compat_requested"])
        self.assertTrue(rejected["requires_host_restart"])
        self.assertNotIn("boot_display", rejected)
        self.assertNotIn("boot_readbacks", normal)
        self.assertTrue(normal["first_login_marker_cleared"])
        self.assertEqual(normal["boot_display"], dict(compatibility=False, width=1920, readback=False))

    def test_restore_uses_native_clock_across_rotation_and_keeps_partial_attempts(self):
        archive = Archive()
        with ZipFile(archive, "w") as z:
            z.writestr("manifest.json", json.dumps(dict(schema=1, logs=BOTH)))
            z.writestr(BOTH[0], "1 mono=3 import phase=data\n2 host started previous other\n"
                       "10 mono=30 import phase=verify\n11 mono=37 import phase=system\n")
            z.writestr(BOTH[1], "3 mono=40 import phase=data /private/foo\n4 mono=45 import phase=secret\n"
                       "5 mono=48 import phase=commit\n6 mono=50 import finished ok=1 cancelled=0\n"
                       "7 mono=60 import phase=verify\n8 mono=61 import finished ok=0 cancelled=1\n")
        result = inspect(archive)
        self.assertFalse(result["launches"])
        partial, good, cancelled = result["imports"]
        self.assertNotIn("ok", partial)
        self.assertNotIn("verify_to_finish_ms", partial)
        self.assertEqual(good, dict(first_event_ms=10, phase_offsets_ms=dict(verify=0, system=7, commit=18),
                                    ok=True, cancel_requested=False, verify_to_finish_ms=20))
        self.assertTrue(cancelled["cancel_requested"])
        self.assertFalse(cancelled["ok"])

    def test_restore_never_joins_attempts_across_restart_or_clock_reset(self):
        from inspect_preview_log import import_attempts
        attempts = import_attempts(["10 mono=30 import phase=verify", "11 mono=31 import phase=verify",
                                    "12 mono=2 import finished ok=1 cancelled=0", "13 mono=3 import phase=verify",
                                    "14 launch requested", "15 mono=7 import finished ok=0 cancelled=0"])
        self.assertEqual(len(attempts), 5)
        self.assertTrue(all("verify_to_finish_ms" not in row for row in attempts))
        self.assertEqual(len(import_attempts(["10 mono=3 import phase=verify"]*30)), 16)

    def test_launch_pressure_separates_growth_from_measured_bytes(self):
        event = "2 mono=1 guest launch pressure page=1 live=183 measured=182 KiB=5242880 pendingKiB=110592 surplusMiB=42"
        first, second = summarize(["1 launch requested", event, event + " /private/foo",
                                   event.replace("measured=182", "measured=184"),
                                   event.replace("MiB=42", "MiB=640"),
                                   event.replace("pendingKiB=110592", "pendingKiB=0"),
                                   "3 launch requested"] + [event] * 20)
        self.assertEqual(first["launch_pressure_snapshots"], [
            dict(page=True, live=183, measured=182, estimated_kib=5242880,
                 reserved_growth_kib=110592, host_growth_budget_mib=42)])
        self.assertEqual(len(second["launch_pressure_snapshots"]), 16)

    def test_gui_loss_is_a_snapshot_not_an_oom_classification(self):
        event = "2 mono=1 guest GUI loss pid=272 requested=0 live=184 measured=184 KiB=5693688 departingKiB=0"
        first, second = summarize(["1 launch requested", event, event+" /private/foo",
                                   event.replace("live=184", "live=180"),
                                   event.replace("requested=0", "requested=3"),
                                   "3 launch requested"] + [event.replace("requested=0", "requested=1")] * 18)
        self.assertEqual(first["gui_sigkill_snapshots"], [
            dict(guest_pid=272, guest_request_observed=False, live=184, measured=184,
                 estimated_kib=5693688, departing_estimated_kib=None)])
        self.assertEqual(len(second["gui_sigkill_snapshots"]), 16)
        self.assertTrue(second["gui_sigkill_snapshots"][0]["guest_request_observed"])
        self.assertNotIn("guest_lost_records", first)

    def test_main_stall_uses_only_process_fault_rate_and_pid(self):
        event = "2 mono=1 guest stall pid=272 minorPerSec=677000"
        invalid = [event + " /private/foo", event.replace("677000", "127000"),
                   event.replace("677000", "677001"), event.replace("272", "1")]
        first, second = summarize(["1 launch requested", event, *invalid,
                                   "3 launch requested"] + [event] * 22)
        self.assertEqual(first["guest_main_stalls"],
                         [dict(guest_pid=272, process_minor_faults_per_second=677000)])
        self.assertEqual(len(second["guest_main_stalls"]), 16)
        self.assertNotIn("process_outcomes", first)

    def test_main_thread_snapshot_is_bounded_and_numeric(self):
        event = "2 mono=1 guest main pid=277 tick=6 seq=98417 pending=0 mach=0 number=6 attempts=0"
        invalid = [event + " /private/foo", event.replace("seq=98417", "seq=0"),
                   event.replace("number=6", "number=1024"), event.replace("mach=0", "mach=2"),
                   event.replace("seq=98417", "seq=4294967295")]
        run, = summarize(["1 launch requested", event, *invalid, event.replace("tick=6", "tick=40")])
        first, last = run["guest_main_calls"]
        self.assertEqual((first["guest_pid"], first["sequence"], first["pending"]), (277, 98417, 0))
        self.assertEqual((last["tick"], last["number"]), (40, 6))
        bounded, = summarize(["1 launch requested"] + [event] * 55)
        self.assertEqual(len(bounded["guest_main_calls"]), 48)

    def test_guest_progress_keeps_distinct_snapshots_without_addresses(self):
        event = ("2 mono=1 guest checkpoint pid=325 tick=20 peak=6 high=1 tcp=0 reads=0 mach=1 "
                 "tcpFail=0 pendingErr=2 lockFail=3")
        run, = summarize(["1 launch requested", event, event + " /private/foo",
                          event.replace("tick=20", "tick=40"), event.replace("peak=6", "peak=0"),
                          event.replace("pid=325", "pid=4294967295")])
        first, second = run["guest_checkpoints"]
        self.assertEqual((first["tick"], second["tick"]), (20, 40))
        self.assertEqual(first["peak_equal_samples"], 6)
        self.assertEqual(first["pending_errors"], 2)
        self.assertEqual(first["tcp_attempts"], 0)
        bounded, = summarize(["1 launch requested"] + [event] * 60)
        self.assertEqual(len(bounded["guest_checkpoints"]), 48)

    def test_proxy_wait_snapshot_is_bounded_and_not_an_expiry(self):
        sample = ("web wait pid=347 code=7 ms=8040 workers=5 settled=5 live=178 measured=178 "
                  "reserveMiB=284 totalKiB=4507472 sumKiB=500000 peakKiB=235716")
        cases = [sample, sample + " private", sample.replace("code=7","code=9"),
                 sample.replace("settled=5","settled=6"), sample.replace("284","641"),
                 sample.replace("235716","500001"), sample.replace("8040","10000")]
        run, = summarize(["1 launch requested"] + [f"2 mono=35 {s}" for s in cases])
        item, = run["web_wait_samples"]
        self.assertEqual((item["reason"], item["pid"], item["peak_kib"]), ("budget", 347, 235716))
        self.assertNotIn("web_proxy_expired", run)

    def test_web_queue_depth_requires_one_matching_waiter(self):
        run, = summarize("""1 launch requested
2 mono=15 web request id=30 ageMs=0 reserveMiB=608 recent=1
3 mono=15 web queue pid=350 depth=2
4 mono=15 web queue pid=355 depth=3
5 mono=16 web fork id=30 pid=350
6 mono=17 web request id=31 ageMs=0 reserveMiB=596 recent=1
7 mono=17 web queue pid=353 depth=3
8 mono=18 web queue pid=353 depth=2
9 mono=19 web fork id=31 pid=353
10 mono=1200 web enter pid=350
11 mono=4100 web enter pid=353""".splitlines())
        first, second = run["web_requests"]["matched"]
        self.assertEqual(first["queue_depth"], 2)
        self.assertNotIn("queue_depth", second)

    def test_web_requests_match_across_retries_and_interleaved_children(self):
        first, second = summarize("""1 launch requested
2 mono=10 web request id=1 ageMs=0 reserveMiB=230 recent=1
3 mono=11 web deferred id=1
4 mono=10010 web request id=1 ageMs=10000 reserveMiB=228 recent=0
5 mono=10030 web enter pid=317
6 mono=10020 web fork id=1 pid=317
7 mono=10033 web request id=2 ageMs=0 reserveMiB=640 recent=1
8 mono=10034 web fork id=2 pid=318
9 mono=10099 web enter pid=318
10 mono=10170 guest exit component=com.apple.WebKit.WebContent pid=317 status=256
11 mono=10180 guest exit component=com.apple.WebKit.WebContent pid=318 status=9
12 launch requested
13 mono=10201 web request id=1 ageMs=0 reserveMiB=0 recent=0
14 mono=10202 web request id=2 ageMs=0 reserveMiB=0 recent=0 private
15 mono=10203 web request id=3 ageMs=0 reserveMiB=641 recent=0
16 mono=10204 web fork id=1 pid=317
17 mono=10205 web enter pid=317
18 mono=10207 web fork id=4 pid=317""".splitlines())
        stats = first["web_requests"]
        self.assertEqual((stats["observed"], stats["retried"]), (2, 1))
        self.assertEqual(stats["matched"][0], dict(id=1, pid=317, attempts=2, age_ms=10000,
                         request_to_entry_ms=10020, exit_one_after_entry_ms=140))
        self.assertNotIn("exit_one_after_entry_ms", stats["matched"][1])
        self.assertEqual(second["web_requests"], dict(observed=1, retried=0, matched=[]))

    def test_push_policy_and_cloud_executions_are_distinct(self):
        first, second, last = summarize("""0 launch requested
1 mono=1 guest apple push enabled=1
2 mono=2 guest exec component=cloudphotod
3 mono=3 guest exec component=syncdefaultsd
4 launch requested
5 mono=5 guest apple push enabled=0
6 launch requested
7 mono=7 guest apple push enabled=1 private""".splitlines())
        self.assertTrue(first["apple_push_job_enabled"])
        self.assertEqual(first["account_execs"], {"cloudphotod": 1, "syncdefaultsd": 1})
        self.assertFalse(second["apple_push_job_enabled"])
        self.assertNotIn("apple_push_job_enabled", last)

    def test_extended_services_are_independent_of_push(self):
        first, second, last = summarize("""0 launch requested
1 mono=1 guest extended app services enabled=1
2 mono=2 guest apple push enabled=0
3 launch requested
4 mono=4 guest extended app services enabled=0
5 launch requested
6 mono=6 guest extended app services enabled=1 private""".splitlines())
        self.assertTrue(first["extended_app_services_enabled"])
        self.assertFalse(first["apple_push_job_enabled"])
        self.assertFalse(second["extended_app_services_enabled"])
        self.assertNotIn("extended_app_services_enabled", last)

    def test_account_gate_reports_slots_separately_from_execs(self):
        services = ["akd", "appleaccountd", "AuthKitUIMacService", "appleidsetupd", "cdpd",
                    "amsaccountsd", "adid", "ctkd", "followupd", "biometrickitd"]
        events = ["1 mono=11 guest account gate kind=1 slotOk=0 focused=1 live=1"]
        events.extend(f"{i+1} mono={i+11} guest account gate kind={i} slotOk=1 focused=0 live=278"
                      for i in range(1, len(services)+1))
        first, second = summarize(["0 launch requested", *events, "20 launch requested"])
        tail = rotated_session(["0 session running=1 pid=4183 exit=0 stage=4 gpu=ready direct=1 frame=1 "
                                "elapsedSec=37 rssKiB=100 presents=2", *events, "20 mono=20 child exit pid=4183",
                                *events])
        for run in (first, tail):
            self.assertEqual(run["account_gate_counts"],
                             {name: {"granted": 1, "denied": int(name == "akd")} for name in services})
            samples = run["account_gate_samples"]
            self.assertEqual(samples[0], dict(mono_ms=11, service="akd", slot_granted=False, focused=True, live=1))
            self.assertEqual([s["service"] for s in samples[1:]], services)
            self.assertEqual(samples[-1], dict(mono_ms=21, service="biometrickitd", slot_granted=True,
                                               focused=False, live=278))
            self.assertNotIn("account_execs", run)
        self.assertNotIn("account_gate_counts", second)
        self.assertNotIn("account_gate_samples", second)

    def test_account_gate_samples_are_bounded_and_reset_on_child_start(self):
        lines = ["0 launch requested"] + [
            f"{i} mono={i} guest account gate kind=2 slotOk=1 focused=0 live=170" for i in range(1, 34)]
        run, = summarize(lines)
        self.assertEqual(run["account_gate_counts"]["appleaccountd"], {"granted": 33, "denied": 0})
        self.assertEqual([s["mono_ms"] for s in run["account_gate_samples"]], list(range(2, 34)))
        reset, = summarize([*lines, "34 mono=34 child start pid=42"])
        self.assertNotIn("account_gate_counts", reset)
        self.assertNotIn("account_gate_samples", reset)

    def test_account_gate_rejects_unknown_and_private_fields(self):
        invalid = ["kind=0 slotOk=1 focused=1 live=1", "kind=11 slotOk=1 focused=1 live=1",
                   "kind=010 slotOk=1 focused=1 live=1", "kind=10 slotOk=1 focused=1 live=1 private",
                   "kind=06 slotOk=1 focused=1 live=1", "kind=9 slotOk=1 focused=1 live=1 private",
                   "kind=01 slotOk=1 focused=1 live=1", "kind=1 slotOk=2 focused=1 live=1",
                   "kind=1 slotOk=1 focused=-1 live=1", "kind=1 slotOk=1 live=1",
                   "kind=1 slotOk=1 focused=1 live=0", "kind=1 slotOk=1 focused=1 live=279",
                   "kind=1 slotOk=1 focused=1 live=1１", "kind=1 slotOk=1 focused=1 live=1 live=2",
                   "kind=1 slotOk=1 focused=1 live=1 user@example.invalid", "kind=1 token=private slotOk=1 focused=1 live=1"]
        run, = summarize(["0 launch requested", *["1 mono=1 guest account gate " + fields for fields in invalid]])
        self.assertNotIn("account_gate_counts", run)
        self.assertNotIn("account_gate_samples", run)
        self.assertNotRegex(json.dumps(run), "example|private|token")

    def test_account_and_store_counts_are_scoped_to_the_launch(self):
        events = """1 mono=1 guest exec component=akd
2 mono=2 guest exec component=akd
3 mono=3 guest exec component=App Store
4 mono=4 guest fault component=AuthKitUIMacService pid=31 signal=11 code=1
5 mono=5 guest lost pid=32 signal=9 component=akd
6 mono=6 guest exit component=App Store pid=33 status=256
7 mono=7 guest reaped pid=34 exit=0 component=bird
8 mono=8 guest exec component=biometrickitd""".splitlines()
        first, second = summarize(["0 launch requested", *events, "20 launch requested"])
        tail = rotated_session(["0 session running=1 pid=4183 exit=0 stage=4 gpu=ready direct=1 frame=1 "
                                "elapsedSec=37 rssKiB=100 presents=2", *events, "20 mono=20 child exit pid=4183",
                                *events])
        for run in (first, tail):
            self.assertEqual(run["account_execs"], {"akd": 2, "App Store": 1, "biometrickitd": 1})
            self.assertEqual(run["account_fault_reports"], {"AuthKitUIMacService": {"signal_11": 1}})
            self.assertEqual(run["process_outcomes"], {"akd": {"host_signal_9": 1}, "bird": {"host_exit_0": 1},
                                                       "App Store": {"guest_exit_1": 1}})
            self.assertNotIn("guest_worker_events", run)
        for field in ("account_execs", "account_fault_reports", "process_outcomes"):
            self.assertNotIn(field, second)

    def test_account_events_reject_unknown_names_and_invalid_fields(self):
        events = ["exec component=akd.extra", "exec component=AppleIDSettings user@example.invalid",
                  "exec component=biometrickitd.pearl",
                  "lost pid=42 signal=9 component=appleaccountd /private/path",
                  "exit component=App Store Helper pid=42 status=256",
                  "fault component=cloudd pid=42 signal=11 code=1 /private/path",
                  "fault component=cloudd pid=42 signal=65 code=1",
                  "fault component=appleidsetupd pid=42 signal=11 code=256",
                  "fault component=akd pid=2147483648 signal=11 code=1"]
        run, = summarize(["0 launch requested", *["1 mono=1 guest " + e for e in events]])
        for field in ("account_execs", "account_fault_reports", "process_outcomes"):
            self.assertNotIn(field, run)
        self.assertNotRegex(json.dumps(run), "example|private|extra")

    def test_reaper_and_guest_wait_have_distinct_encodings(self):
        events = """1 mono=1 guest exec component=coreaudiod
2 mono=2 guest exec component=com.apple.audio.SandboxHelper
3 mono=3 guest exec component=com.apple.audio.SandboxHelper
4 mono=4 guest lost pid=293 signal=15 component=com.apple.audio.SandboxHelper
5 mono=5 guest lost pid=300 signal=15 component=com.apple.audio.SandboxHelper
6 mono=6 guest exit component=com.apple.WebKit.WebContent pid=305 status=256
7 mono=7 guest exit component=com.apple.WebKit.WebContent pid=307 status=0
8 mono=8 guest reaped pid=308 exit=1 component=com.apple.WebKit.WebContent
9 mono=9 guest exit component=WeChatAppEx pid=12 status=133
10 mono=10 guest lost pid=309 signal=9 component=com.apple.WebKit.WebContent
11 mono=11 guest reaped pid=310 exit=0 component=audiomxd""".splitlines()
        expected = {"com.apple.audio.SandboxHelper": {"host_signal_15": 2},
                    "com.apple.WebKit.WebContent": {"guest_exit_1": 1, "guest_exit_0": 1,
                                                     "host_exit_1": 1, "host_signal_9": 1},
                    "WeChatAppEx": {"guest_signal_5": 1}, "audiomxd": {"host_exit_0": 1}}
        first, second = summarize(["0 launch requested", *events, "12 launch requested"])
        self.assertEqual(first["faults"], 0)
        self.assertEqual(first["guest_lost_records"], 3)
        self.assertEqual(first["audio_execs"], {"coreaudiod": 1, "com.apple.audio.SandboxHelper": 2})
        self.assertEqual(first["process_outcomes"], expected)
        self.assertEqual(first["last_wait_status"]["com.apple.WebKit.WebContent"], 0)
        self.assertNotIn("process_outcomes", second)
        tail = rotated_session(["0 session running=1 pid=4183 exit=0 stage=4 gpu=ready direct=1 frame=1 "
                                "elapsedSec=37 rssKiB=100 presents=2", *events, "12 mono=12 child exit pid=4183",
                                *events])
        self.assertEqual(tail["process_outcomes"], expected)

    def test_unknown_or_malformed_exits_are_not_decoded(self):
        events = ["lost pid=7 signal=-1 component=WeChat", "lost pid=7 signal=65 component=WeChat",
                  "reaped pid=7 signal=9 component=WeChat", "lost pid=7 exit=1 component=WeChat",
                  "reaped pid=7 exit=256 component=WeChat", "exit component=coreaudiod pid=7 status=65536",
                  "reaped pid=7 exit=1 component=private", "exec component=coreaudiod private",
                  "lost pid=7 signal=9 component=com.apple.audio.SandboxHelper.extra"]
        run, = summarize(["0 launch requested", *["1 mono=2 guest " + e for e in events]])
        for field in ("process_outcomes", "audio_execs", "host_signal_9_by_component", "last_wait_status"):
            self.assertNotIn(field, run)

    def test_native_crash_matches_original_pid_and_time(self):
        lines = """10 host APP_CRASH other time pid reason rss pss 6 40 -1 -1 -1
11 crash native pid tid signo code 40 42 11 1
12 native crash frame libreims_vgpu.so 6 40 42 0 4096
12 native crash frame libiharmony.so 6 40 42 0 8192
13 native crash frame libnative_window.so 7 40 42 1 8192
14 native crash frame other 6 40 42 1 -1
15 native crash frame /private.so 6 40 42 2 16
16 host APP_CRASH other time pid reason rss pss 9 43 -1 -1 -1
17 crash native pid tid signo code 43 43 0 0""".splitlines()
        self.assertEqual(native_crashes(lines), [
            dict(time_ms=6, pid=40, tid=42, signal=11, code=1,
                 frames=[dict(frame=0, module="libreims_vgpu.so", pc="0x1000"),
                         dict(frame=1, module="other", pc=None)])])

    def test_startup_policy_does_not_cross_host_restart(self):
        a, b, c = summarize("""1 host started previous other
2 host process pid 70
3 launch requested
4 mono=8 gpu display requested=readback
5 mono=9 desktop web warmup suppressed=1
6 launch requested
7 host started previous other
8 host process pid 71
9 launch requested""".splitlines())
        self.assertEqual((a["host_pid"], a["display_requested"], a["web_warmup_suppressed"]),
                         (70, "readback", True))
        self.assertEqual(b["display_requested"], "readback")
        self.assertNotIn("web_warmup_suppressed", b)
        self.assertEqual(c["host_pid"], 71)
        self.assertNotIn("display_requested", c)

    def test_host_limits_and_system_swap_have_different_lifetimes(self):
        first, second, third = summarize("""1 host started previous other
2 host limits rssKiB vssKiB jsHeapKiB -1 -1 458752
3 launch requested
4 mono=1 system swap totalKiB=41943040 freeKiB=39974500
5 mono=2 system swap totalKiB=41943040 freeKiB=41200000
6 mono=3 system swap totalKiB=1 freeKiB=2
7 mono=4 system swap totalKiB=41943040 freeKiB=0/private
8 session running=1 pid=77 exit=0 stage=3 gpu=ready direct=1 frame=1 elapsedSec=44 rssKiB=459340 presents=9
9 session running=1 pid=77 exit=0 stage=3 gpu=ready direct=1 frame=1 elapsedSec=54 rssKiB=457816 presents=9
10 mono=5 INFO reims_vgpu::pipeline: create graphics=1 words=202562 fragment=199382 elapsed_us=20058587 ok=1
11 session running=1 pid=77 exit=0 stage=4 gpu=ready direct=1 frame=1 elapsedSec=58 rssKiB=402872 presents=52
12 mono=6 INFO reims_vgpu::pipeline: create graphics=0 words=123 fragment=0 elapsed_us=22222222 ok=1
13 launch requested
14 mono=7 system swap totalKiB=0 freeKiB=0
15 host started previous other
16 host limits rssKiB vssKiB jsHeapKiB 512 1024 256/private
17 launch requested""".splitlines())
        self.assertEqual(first["host_limits_kib"], dict(rss=None, vss=None, js_heap=458752))
        self.assertEqual(first["host_rss_peak_kib"], 459340)
        self.assertEqual(first["startup_unchanged_presents_sec"], 10)
        self.assertEqual(first["system_swap_used_peak_kib"], 1968540)
        self.assertEqual(first["last_system_swap"], dict(time_ms=5, total_kib=41943040, free_kib=41200000))
        self.assertEqual(first["longest_pre_desktop_create"], dict(
            time_ms=10, graphics=True, words=202562, fragment_words=199382, elapsed_us=20058587, ok=True))
        self.assertEqual(first["longest_create_us"], 22222222)
        self.assertEqual(second["host_limits_kib"], first["host_limits_kib"])
        self.assertEqual(second["system_swap_used_peak_kib"], 0)
        self.assertNotIn("host_rss_peak_kib", second)
        self.assertNotIn("host_limits_kib", third)
        self.assertNotIn("last_system_swap", third)

    def test_swap_review_does_not_count_probes_as_reclaimed_memory(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest swap live=177 measured=177 checked=171 sharing=165 swapKiB=1028880 sharedKiB=675840
3 mono=2 web swap candidate totalKiB=4558404 sharedKiB=675840 usedKiB=41719
4 launch requested
5 guest swap live=177 measured=177 checked=171 sharing=165 swapKiB=1028880 sharedKiB=675841
6 guest swap live=177 measured=177 checked=171 sharing=0 swapKiB=1028880 sharedKiB=1
7 guest swap live=177 measured=177 checked=178 sharing=165 swapKiB=1028880 sharedKiB=675840
8 web swap candidate totalKiB=4558404 sharedKiB=675840 usedKiB=131073
9 web swap candidate totalKiB=4558404 sharedKiB=40000 usedKiB=10001
10 web swap candidate totalKiB=4558404 sharedKiB=675840 usedKiB=41719 extra""".splitlines())
        self.assertEqual(first["last_swap_review"]["sharing"], 165)
        self.assertEqual(first["last_swap_candidate"]["adjusted_kib"], 4516685)
        self.assertEqual(first["web_swap_candidates"], 1)
        self.assertNotIn("last_swap_candidate", second)
        self.assertNotIn("last_swap_review", second)

    def test_interactive_candidate_is_not_a_launch_or_pressure_boundary(self):
        run, = summarize("""1 launch requested
2 mono=1 web workers live=3 measured=3 sumKiB=210000 largestKiB=110000 residualKiB=0 interval=1
3 mono=2 web accounting totalKiB=4350000 sharedSwapKiB=710000
3 mono=2 web interactive focus=1 current=1 new=0 candidate=0
4 mono=2 web pages=3 live=187 measured=187 estimatedKiB=4350000 room=1 delay=1 navigation=0
5 mono=2 web overlap proxyEligible=0 navExcessKiB=188464 queueExcessKiB=24624
6 mono=10001 web workers live=3 measured=3 sumKiB=210000 largestKiB=110000 residualKiB=0 interval=1
7 mono=10002 web accounting totalKiB=4350000 sharedSwapKiB=0
7 mono=10002 web pages=3 live=187 measured=187 estimatedKiB=4350000 room=1 delay=1 navigation=0
8 mono=10002 web overlap proxyEligible=0 navExcessKiB=188464 queueExcessKiB=24624
9 mono=10003 web interactive focus=1 current=1 new=1 candidate=1
10 mono=10004 web interactive focus=0 current=0 new=1 candidate=1
11 mono=10005 web interactive focus=1 current=1 new=1 candidate=1 extra
12 mono=10006 web interactive focus=1 current=1 new=0 candidate=1""".splitlines())
        self.assertEqual(run["web_interactive_samples"], 3)
        self.assertEqual(run["web_interactive_candidates"], 2)
        self.assertEqual(run["web_retry_candidates"], 1)
        self.assertEqual(run["web_shared_swap_peak_kib"], 710000)
        self.assertEqual(run["last_web_accounting"], dict(time_ms=7, total_kib=4350000, shared_swap_kib=0))
        self.assertEqual(run["guest_estimate_max_kib"], 4350000)
        self.assertEqual(run["longest_web_pressure"]["samples"], 2)
        self.assertFalse(run.get("web_navigation_attempts"))

    def test_web_pair_budget_is_only_a_candidate(self):
        run, = summarize("""1 launch requested
2 mono=1 web pair reserveMiB=0 largestKiB=573180 candidate=0
3 mono=2 web pair reserveMiB=640 largestKiB=573180 candidate=1
4 mono=3 web pair reserveMiB=641 largestKiB=573180 candidate=1
5 mono=4 web pair reserveMiB=640 largestKiB=655361 candidate=1
6 mono=5 web pair reserveMiB=640 largestKiB=131072 candidate=0
7 mono=6 web pair reserveMiB=640 largestKiB=573180 candidate=1 private
8 mono=7 web pair reserveMiB=640 largestKiB=573180
9 mono=8 web demand workers=3 reserveMiB=578 retry=1
10 mono=9 web demand workers=3 reserveMiB=127 retry=1
11 mono=10 web demand workers=1 reserveMiB=640 retry=1
12 mono=11 web demand workers=3 reserveMiB=640 retry=1 private""".splitlines())
        self.assertEqual(run["last_web_demand"], dict(time_ms=9, workers=3, reserve_mib=578, retry=True))
        self.assertEqual(run["web_demand_candidates"], 1)
        self.assertEqual(run["last_web_pair"], dict(time_ms=3, reserve_mib=640,
                                                    largest_kib=573180, candidate=True))
        self.assertEqual(run["web_pair_samples"], 2)
        self.assertEqual(run["web_pair_candidates"], 1)
        self.assertNotIn("web_navigation_attempts", run)
        self.assertNotIn("guest_estimate_max_kib", run)

    def test_invalid_shared_swap_amount_is_not_a_credit(self):
        run, = summarize(["1 launch requested", "2 web accounting totalKiB=7 sharedSwapKiB=8",
                          "3 web accounting totalKiB=3 sharedSwapKiB=1 extra",
                          "4 web accounting totalKiB=9999999999 sharedSwapKiB=1"])
        self.assertNotIn("last_web_accounting", run)

    def test_framework_memory_hint_is_not_package_usage(self):
        first, second = summarize(["1 launch requested", "2 app manager memory MB 512",
                                   "3 system memory totalKiB availableKiB freeKiB 24449524 6355968 237312",
                                   "3 mono=5 memory view physicalKiB=24449524 guestKiB=8388608",
                                   "4 launch requested", "5 app manager memory MB -1",
                                   "5 mono=8 memory view physicalKiB=1024 guestKiB=8388608",
                                   "6 app manager memory MB 0", "7 app manager memory MB 1024 extra"])
        self.assertEqual(first["app_manager_memory_mb"], 512)
        self.assertEqual(first["system_total_kib"], 24449524)
        self.assertEqual(first["guest_visible_kib"], 8388608)
        self.assertNotIn("guest_visible_kib", second)
        self.assertNotIn("app_manager_memory_mb", second)

    def test_safari_order_and_web_observations_use_monotonic_time(self):
        lines = """91 launch requested
92 mono=1 guest exec component=Terminal
93 mono=2 guest exec component=Terminal
94 mono=3 guest exec component=System Settings
95 mono=4 guest exec component=/private/name
96 mono=5 guest exec component=com.apple.WebKit.WebContent
97 mono=6 OHOS panel nv12 samples=120 sparse=0
98 mono=20 guest exec component=Safari
99 mono=19 guest exec component=com.apple.WebKit.GPU
80 mono=21 web pages=0 live=0 measured=0 estimatedKiB=0 room=1 delay=0 navigation=0
81 mono=22 web pages=0 live=4 measured=5 estimatedKiB=7 room=1 delay=0 navigation=0
82 mono=23 web pages=0 live=173 measured=172 estimatedKiB=3969828 room=1 delay=0 navigation=0
82 mono=24 guest exec component=com.apple.WebKit.WebContent
83 mono=25 guest exec component=com.apple.WebKit.Networking
84 mono=26 guest exec component=com.apple.WebKit.GPU
85 mono=27 OHOS panel nv12 samples=120 sparse=121
86 mono=30 OHOS panel nv12 samples=120 sparse=1
87 mono=31 guest exec component=com.apple.WebKit.WebContent
88 mono=32 guest exec component=WeChat
89 mono=33 OHOS panel nv12 samples=120 sparse=0""".splitlines()
        run, = summarize(lines)
        observed = run["after_safari_exec"]
        self.assertEqual(observed["prior_app_execs"], ["Terminal", "System Settings"])
        self.assertEqual(observed["first_web_sample"], dict(offset_ms=3, live=173, measured=172, estimated_kib=3969828))
        self.assertEqual(observed["execs"]["com.apple.WebKit.WebContent"], dict(count=2, first_ms=4, last_ms=11))
        self.assertEqual(observed["execs"]["com.apple.WebKit.GPU"]["count"], 1)
        self.assertEqual(observed["first_nv12_batch_ms"], 10)
        self.assertEqual(observed["observed_ms"], 13)
        self.assertNotIn("private", str(run))
        self.assertFalse(any(key.startswith("_") for key in run))
        again, = summarize(lines + ["90 mono=34 guest exec component=Safari"])
        self.assertEqual(again["after_safari_exec"], dict(time_ms=90, observed_ms=0,
                         prior_app_execs=["Terminal", "System Settings", "WeChat"]))

    def test_safari_sample_does_not_cross_a_desktop_restart_or_host_kill_notice(self):
        lines = ["1 launch requested", "2 mono=10 guest exec component=WindowServer",
                 "3 mono=20 guest exec component=Terminal", "4 mono=30 guest exec component=Safari"]
        for boundary in ("child start pid=5", "guest exec component=WindowServer",
                         "guest exit component=WindowServer pid=5 status=9"):
            run, = summarize(lines + ["5 mono=40 " + boundary, "6 mono=50 guest exec component=com.apple.WebKit.GPU"])
            self.assertNotIn("after_safari_exec", run)
        run, = summarize(lines + ["5 host started previous other pid reason sub rssKiB -1 2 -1 0",
                                  "6 host APP_KILLED OomKiller time pid reason rss pss 4 2061 -1 0 0",
                                  "7 mono=90 guest exec component=com.apple.WebKit.GPU"])
        self.assertEqual(run["after_safari_exec"], dict(time_ms=4, observed_ms=0, prior_app_execs=["Terminal"]))

    def test_web_exec_gap_keeps_host_signals_separate_from_guest_wait_status(self):
        cooldown = "2 mono=200 web cooldown seconds=4 workerKiB=515420"
        next_page = "3 mono=60400 guest exec component=com.apple.WebKit.WebContent"
        lines = ["1 launch requested", "2 mono=200 guest lost pid=334 signal=9 component=com.apple.WebKit.WebContent",
                 "2 mono=200 guest lost pid=7 signal=9", "2 mono=200 guest lost pid=8 signal=9 component=private",
                 cooldown, next_page, "4 mono=62000 guest exec component=com.apple.WebKit.WebContent",
                 "5 mono=63000 guest exit component=WeChatAppEx pid=291 status=5",
                 "6 mono=64000 guest exit component=WeChat pid=286 status=5"]
        run, = summarize(lines)
        self.assertEqual(run["web_next_exec_max_gap_ms"], 60200)
        self.assertEqual(run["host_signal_9_by_component"], {"com.apple.WebKit.WebContent": 1})
        self.assertEqual(run["last_wait_status"], {"WeChatAppEx": 5, "WeChat": 5})
        for restart in ["child start pid=1", "guest exit component=WindowServer pid=2 status=9"]:
            run, = summarize(["1 launch requested", cooldown, "2 mono=201 " + restart, next_page])
            self.assertNotIn("web_next_exec_max_gap_ms", run)
        run, = summarize(["1 launch requested", cooldown])
        self.assertNotIn("_web_loss", run)

    def test_texture_samples_are_bounded_labels_not_create_failures(self):
        events = ["remap", "remap", "surface_busy", "unbound", "view_mismatch",
                  "unsupported_state", "surface_refused", "remap private", "other"]
        run, next_run = summarize(["1 launch requested"] +
                                  ["2 mono=1 gpu texture event=" + name for name in events] +
                                  ["3 launch requested"])
        self.assertEqual(run["texture_event_samples"], {
            "remap": 2, "surface_busy": 1, "unbound": 1, "view_mismatch": 1,
            "unsupported_state": 1, "surface_refused": 1})
        self.assertEqual(run["failed_creates"], 0)
        self.assertNotIn("texture_event_samples", next_run)

    def test_present_plateau_before_desktop(self):
        def sample(sec, count=2, pid=1, stage=3):
            return (f"{1000+sec*1000} session running=1 pid={pid} exit=0 stage={stage} gpu=ready "
                    f"direct=1 frame=1 elapsedSec={sec} rssKiB=180000 presents={count}")
        start = ["1000 launch requested"]
        samples = [sample(53), sample(63), sample(133)]
        run, = summarize(start + samples + [sample(134, 3), sample(135, 3, stage=4), sample(300, 3, stage=4)])
        self.assertEqual(run["startup_unchanged_presents_sec"], 80)
        self.assertNotIn("_startup_sample", run)
        run, = summarize(start + [sample(53), sample(52)])
        self.assertNotIn("startup_unchanged_presents_sec", run)
        for gap in ([sample(70, pid=3)], [sample(70, count=3)],
                    ["70000 mono=33 child start pid=1"], ["70000 mono=33 guest exit component=WindowServer pid=2 status=9"]):
            run, = summarize(start + [sample(53)] + gap + [sample(133)])
            self.assertLess(run.get("startup_unchanged_presents_sec", 0), 80)

    def test_wait_for_first_frame_after_a_warm_restart(self):
        def sample(sec, count=3910, frame=0, pid=2116):
            return (f"{1000+sec*1000} session running=1 pid={pid} exit=0 stage=3 gpu=ready "
                    f"direct={frame} frame={frame} elapsedSec={sec} rssKiB=310000 presents={count}")
        start = ["1000 launch requested"]
        waiting = [sample(20), sample(60), sample(140)]
        run, = summarize(start + waiting + [sample(141, 3911, 1), sample(144, 3911, 1)])
        self.assertEqual(run["startup_no_frame_sec"], 120)
        self.assertEqual(run["startup_unchanged_presents_sec"], 3)
        run, = summarize(start + [sample(20, 0), sample(60, 0), sample(150, pid=2222)])
        self.assertEqual(run["startup_no_frame_sec"], 40)
        self.assertNotIn("startup_unchanged_presents_sec", run)
        for reset in ["141100 mono=123 child start pid=2",
                      "141100 mono=123 guest exit component=WindowServer pid=2 status=9"]:
            run, = summarize(start + waiting + [reset, sample(180)])
            self.assertNotIn("startup_no_frame_sec", run)

    def test_legacy_profile_does_not_imply_first_frame(self):
        profile = ("profile dynamicRendering=0 dynamicState=0 nullDescriptor=0 "
                   "robustImageAccess=0 robustImageAccess2=0")
        prefix = "2 mono=1 INFO reims_vgpu::startup: "
        run, = summarize(["1 launch requested", prefix + "test ceiling=Vulkan1.2",
                          prefix + profile, prefix + profile + " /private", "3 mono=2 gpu init state=ready"])
        self.assertEqual(run["vulkan"], ["test ceiling=Vulkan1.2", profile])
        self.assertNotIn("desktop_stage_ms", run)

    def test_session_request_is_not_desktop_ready(self):
        lines = ["100 launch requested", "101 mono=1 launchd trial=session",
                 "102 mono=2 child start pid=1 audio=1", "103 mono=3 guest exec component=launchctl",
                 "104 mono=4 guest exec component=mine-desktop-backdrop",
                 "105 mono=5 guest exec component=mine-desktop-backdrop"]
        run, = summarize(lines)
        self.assertEqual(run["launchd_trial"], "session")
        self.assertEqual(run["backdrop_exec_ms"], 4)
        self.assertIsNone(run["backdrop_ms"])
        run, = summarize(lines + ["106 mono=6 child start pid=2 audio=1"])
        self.assertNotIn("backdrop_exec_ms", run)

    def test_trial_keeps_pressure_reasons_separate(self):
        rows = ["1 launch requested", "2 mono=1 launchd trial=desktop",
                "3 mono=2 child start pid=2 audio=1"]
        for count, reason in [(4, "slots"), (8, "slots"), (1, "task"), (2, "fork")]:
            rows.append(f"4 mono=3 spawn pressure count={count} limit=181 live=165 "
                        f"pending=0 exited=0 errno=0 reason={reason}")
        run, = summarize(rows)
        self.assertEqual(run["launchd_trial"], "desktop")
        self.assertEqual([run[f"spawn_{r}_observed"] for r in ("slots", "task", "fork")], [8, 1, 2])
        run, = summarize(rows + ["5 mono=4 child start pid=3 audio=1"])
        self.assertNotIn("spawn_slots_observed", run)
        self.assertEqual(run["launchd_trial"], "desktop")

    def test_restarted_desktop_does_not_mix_child_events(self):
        lines = """100 launch requested
101 mono=1 first login armed
102 mono=2 child start pid=1 audio=1
103 mono=3 guest login anchored=1 delayed=0
103 mono=3 guest exec component=SystemUIServer
103 session running=1 pid=1 exit=0 stage=3 gpu=ready direct=1 frame=1
104 mono=4 desktop dock waiting
105 mono=5 desktop backdrop ready
106 mono=6 first login restarting
107 mono=7 child start pid=2 audio=1
108 mono=8 guest login anchored=1 delayed=1""".splitlines()
        run, = summarize(lines)
        self.assertIsNone(run["backdrop_ms"])
        self.assertNotIn("last_frame", run)
        self.assertNotIn("last_direct", run)
        self.assertNotIn("last_stage", run)
        self.assertNotIn("dock_waiting_ms", run)
        self.assertNotIn("system_ui_exec_ms", run)
        self.assertEqual(run["login_anchor_ms"], 8)
        self.assertEqual(run["first_login_restart_ms"], 6)
        run, = summarize(lines + ["110 mono=10 desktop backdrop ready"])
        self.assertEqual(run["backdrop_ms"], 10)

    def test_window_server_restart_inside_child(self):
        lines = """100 launch requested
101 mono=1 launchd trial=setup
102 mono=2 child start pid=1 audio=1
103 mono=3 guest exec component=WindowServer
104 mono=4 guest exec component=SystemUIServer
105 mono=5 guest exec component=Finder
106 mono=6 desktop dock overlay
107 mono=7 desktop backdrop ready
108 session running=1 pid=1 exit=0 stage=4 gpu=ready direct=1 frame=1
109 mono=9 guest exec component=iconservicesagent
110 mono=10 guest fault component=iconservicesagent pid=14 signal=5 code=1
111 mono=11 guest fault component=WindowServer pid=11 signal=5 code=1
112 mono=12 guest exec component=WindowServer
113 session running=1 pid=1 exit=0 stage=4 gpu=ready direct=1 frame=1""".splitlines()
        run, = summarize(lines)
        self.assertEqual(run["launchd_trial"], "setup")
        self.assertEqual(run["window_server_restarts"], 1)
        self.assertEqual(run["window_server_faults"], 1)
        self.assertEqual(run["icon_agent_starts"], 1)
        self.assertEqual(run["icon_agent_faults"], 1)
        self.assertEqual(run["desktop_stage_ms"], 13)
        self.assertFalse(run["desktop_components_seen"])
        self.assertNotIn("dock_overlay_ms", run)
        self.assertNotIn("finder_exec_ms", run)
        run, = summarize(lines + ["114 mono=14 child start pid=2 audio=1",
                                  "115 mono=15 guest exec component=WindowServer"])
        self.assertEqual(run["window_server_restarts"], 1)

    def test_last_frame_after_window_server_exit(self):
        rows = """100 launch requested
101 mono=1 guest exec component=WindowServer
102 mono=2 guest exec component=Finder
103 mono=3 guest exit component=GeneralSettings pid=283 status=256
104 mono=4 guest exit component=WindowServer pid=102 status=6
105 session running=1 pid=1 exit=0 stage=4 gpu=ready direct=1 frame=1""".splitlines()
        run, = summarize(rows)
        self.assertTrue(run["window_server_down"])
        self.assertNotIn("desktop_stage_ms", run)
        self.assertEqual(run["last_wait_status"], {"WindowServer": 6, "GeneralSettings": 256})
        run, = summarize(rows + ["106 mono=6 guest exec component=WindowServer"])
        self.assertNotIn("window_server_down", run)
        self.assertEqual(run["window_server_restarts"], 1)

    def test_splash_timeout_without_dock(self):
        lines = """100 launch requested
101 mono=1 guest exec component=Finder
102 mono=2 desktop backdrop ready
103 mono=3 desktop dock failed
104 session running=1 pid=2 exit=0 stage=4 gpu=ready direct=1 frame=1""".splitlines()
        self.assertFalse(summarize(lines)[0]["desktop_components_seen"])
        self.assertFalse(summarize(lines+["105 mono=5 desktop dock window"])[0]["desktop_components_seen"])
        lines.append("105 mono=5 guest exec component=SystemUIServer")
        for status in ("requested", "accepted", "waiting", "window"):
            self.assertFalse(summarize(lines+[f"105 mono=5 desktop dock {status}"])[0]["desktop_components_seen"])
        for status in ("overlay", "custom"):
            run, = summarize(lines+[f"105 mono=5 desktop dock {status}"])
            self.assertTrue(run["desktop_components_seen"])
            self.assertFalse(run["desktop_complete_at_stage"])
            self.assertEqual(run["desktop_components_ms"], 5)

    def test_desktop_complete_before_stage(self):
        run, = summarize("""100 launch requested
101 mono=1 guest exec component=Finder
102 mono=2 desktop backdrop ready
103 mono=3 guest exec component=SystemUIServer
105 mono=5 desktop dock overlay
107 session running=1 pid=2 exit=0 stage=4 gpu=ready direct=1 frame=1
108 mono=8 desktop dock custom""".splitlines())
        self.assertTrue(run["desktop_complete_at_stage"])
        self.assertEqual(run["desktop_components_ms"], 5)

    def test_login_registration_and_desktop_stage(self):
        stalled, fixed, restarted = summarize("""10 launch requested
11 mono=1 guest login anchored=0 delayed=0
12 mono=2 guest login anchored=1 delayed=0 private
13 session running=1 pid=2 exit=0 stage=3 gpu=ready direct=1 frame=1
20 launch requested
21 mono=3 guest login anchored=0 delayed=0
22 mono=4 guest login anchored=1 delayed=1
29 session running=1 pid=3 exit=0 stage=4 gpu=ready direct=1 frame=1
30 session running=1 pid=3 exit=0 stage=4 gpu=ready direct=1 frame=1
40 launch requested
40 mono=4 first login armed
41 mono=5 guest login anchored=1 delayed=0
41 mono=5 first login restarting
42 mono=6 child start pid=4 audio=1""".splitlines())
        self.assertFalse(stalled["login_anchored"])
        self.assertNotIn("desktop_stage_ms", stalled)
        self.assertTrue(fixed["login_anchored"] and fixed["login_delayed"])
        self.assertEqual(fixed["desktop_stage_ms"], 9)
        self.assertNotIn("login_anchored", restarted)
        self.assertTrue(restarted["first_login"])
        self.assertEqual(restarted["first_login_restart_ms"], 1)
        self.assertNotIn("first_login_restart_ms", fixed)

    def test_dock_process_is_not_a_window(self):
        first, retry = summarize("""100 launch requested
110 mono=10 guest exec component=Dock
111 mono=11 guest exec component=Finder
114 mono=14 desktop backdrop ready
115 mono=15 guest fault component=Dock pid=209 signal=5 code=1
116 session running=1 pid=7 exit=0 stage=3 gpu=ready direct=1 frame=1
116 mono=16 guest mappings freed=78 live=-28 complete=1
116 mono=16 guest fault component=MenuBarAgent pid=140 signal=5 code=1
117 mono=17 desktop dock window private
120 launch requested
124 mono=24 desktop dock requested
125 mono=25 desktop dock accepted
132 mono=32 desktop dock window
133 mono=33 desktop dock overlay
142 mono=42 desktop dock window""".splitlines())
        self.assertEqual(first["dock_exec_ms"], 10)
        self.assertEqual(first["finder_exec_ms"], 11)
        self.assertEqual(first["dock_faults"], 1)
        self.assertEqual(first["mapping_warnings"], 1)
        self.assertEqual(first["menu_faults"], 1)
        self.assertNotIn("mapping_warnings", retry)
        self.assertTrue(first["last_frame"] and first["last_direct"])
        self.assertNotIn("dock_window_ms", first)
        self.assertEqual(retry["dock_requested_ms"], 4)
        self.assertEqual(retry["dock_window_ms"], 12)
        self.assertEqual(retry["dock_overlay_ms"], 13)
        self.assertNotIn("dock_exec_ms", retry)

    def test_pair_and_restart(self):
        archive = Archive()
        with ZipFile(archive, 'w') as z:
            z.writestr('manifest.json', json.dumps(dict(schema=1, logs=BOTH, lostBatches=1)))
            z.writestr(BOTH[0], '10 launch requested\n11 mono=50 OHOS panel writer pending surface=1 q=7 wanted=2 completed=1\n')
            z.writestr(BOTH[1], '''12 mono=56 OHOS panel writer done q=9 wanted=2 completed=2
13 mono=70 INFO reims_vgpu::pipeline: create graphics=1 words=123 fragment=12 elapsed_us=98765 ok=1
14 mono=75 OHOS panel writer done q=7 wanted=2 completed=2
15 mono=76 desktop backdrop ready
16 mono=77 guest fault component=other pid=10 signal=5 code=-1
17 host started previous other
18 mono=80 guest fault component=other pid=10 signal=5 code=-1
19 launch requested
20 mono=90 OHOS panel writer done q=7 wanted=2 completed=2
''')
        result = inspect(archive)
        self.assertEqual(result["lost_batches"], 1)
        first, last = result["launches"]
        self.assertEqual(first["writer_wait_ms"], 25)
        self.assertEqual(first["faults"], 1)
        self.assertEqual(first["backdrop_ms"], 5)
        self.assertEqual(first["longest_create_us"], 98765)
        self.assertIsNone(last["writer_wait_ms"])
        self.assertIsNone(last["backdrop_ms"])
        self.assertNotIn("rotated_session", result)

    def test_session_outliving_both_log_files(self):
        def sample(at, pid, elapsed):
            return (f"{at} session running=1 pid={pid} exit=0 stage=4 gpu=ready direct=1 frame=1 "
                    f"elapsedSec={elapsed} rssKiB=506724 presents=671\n")
        archive = Archive()
        with ZipFile(archive, 'w') as z:
            z.writestr('manifest.json', json.dumps(dict(schema=1, logs=BOTH, lostBatches=0)))
            z.writestr(BOTH[0], sample(1, 2519, 20999))
            z.writestr(BOTH[1], "2 mono=5 spawn pressure count=97728 limit=181 live=173 pending=0 "
                       "exited=0 errno=0 reason=slots\n" + sample(3, 2519, 21032) +
                       sample(4, 9876, 0) + "5 host started previous other\n"
                       "6 host APP_KILLED OomKiller time pid reason rss pss 4 2061 -1 537788 419714\n"
                       "7 launch requested\n" + sample(8, 1234, 1))
        result = inspect(archive)
        self.assertEqual(result["rotated_session"], dict(child_pid=2519, first_sample_ms=1, last_sample_ms=3,
                         elapsed_sec=21032, last_stage=4, last_gpu="ready", host_rss_kib=506724,
                         spawn_slots_observed=97728))
        self.assertEqual(result["host_events"][0]["pid"], 2061)
        run, = result["launches"]
        self.assertEqual(run["start_ms"], 7)

    def test_no_stale_or_truncated_pair(self):
        runs = summarize(['2 launch requested', '3 mono=4 OHOS panel writer pending surface=1 q=7 wanted=2 completed=1',
                          '4 mono=6 child start pid=3 audio=1', '5 mono=9 OHOS panel writer done q=7 wanted=2 completed=2'])
        self.assertIsNone(runs[0]["writer_wait_ms"])

    def test_startup_memory_and_gpu_errors_are_separate_from_host_kills(self):
        lines = """1 launch requested
2 system memory totalKiB availableKiB freeKiB 12000000 6000000 100
3 mono=1 INFO reims_vgpu::startup: api=1.3.309 driver=123
3 mono=1 INFO reims_vgpu::startup: legacy synchronization2=1 subgroupWidth=64
3 mono=1 INFO reims_vgpu::startup: profile=extensions12 rendering=renderPass state=static
4 mono=2 INFO reims_vgpu::startup: missing=maxComputeWorkGroupSize[0] value=512 required=1024
5 mono=3 INFO reims_vgpu::startup: error=noDevice
6 mono=4 INFO reims_vgpu::startup: error=/Users/private
7 mono=5 gpu init state=failed
8 system memory totalKiB availableKiB freeKiB 12000000 5050000 200
9 session running=0 pid=-1 exit=-19 stage=0 gpu=failed direct=0 frame=0
10 system memory totalKiB availableKiB freeKiB 12000000 4000000 10
11 launch requested
12 mono=6 gpu init state=timeout
13 host APP_KILLED OomKiller time pid reason rss pss 3 99 -1 123 0
14 memory level forwarded 2 1
15 mono=7 guest budget live=150 measured=132 estimatedKiB=3074176 reserveMiB=640
16 session running=1 pid=27 exit=0 stage=1 gpu=ready direct=0 frame=0""".splitlines()
        first, last = summarize(lines)
        self.assertEqual(first["first_available_kib"], 6000000)
        self.assertEqual(first["min_available_kib"], 5050000)
        self.assertEqual(first["vulkan"], ["api=1.3.309 driver=123",
                         "legacy synchronization2=1 subgroupWidth=64",
                         "profile=extensions12 rendering=renderPass state=static",
                         "missing=maxComputeWorkGroupSize[0] value=512 required=1024", "error=noDevice"])
        self.assertEqual(first["exit"], -19)
        self.assertEqual(last["gpu_init"], "timeout")
        self.assertEqual(last["memory_notifications"], 1)
        self.assertEqual(last["guest_estimate_max_kib"], 3074176)
        self.assertEqual(last["last_guest_sample"]["measured"], 132)
        self.assertNotIn("exit", last)
        self.assertNotIn("first_available_kib", last)
        self.assertEqual(host_events(lines), [dict(event="APP_KILLED", category="OomKiller",
                                                   time_ms=3, pid=99, reason=-1)])

    def test_web_delay_series_and_cache_check(self):
        row = "web pages=2 live=183 measured=183 estimatedKiB=4541784 room=1 delay=1 navigation=0"
        cache = "INFO reims_vgpu::pipeline: cache bytes=1830120 previous=1527444 extra=1"
        archive = Archive()
        with ZipFile(archive, 'w') as z:
            z.writestr('manifest.json', json.dumps(dict(schema=1, logs=[BOTH[1]], lostBatches=0)))
            z.writestr(BOTH[1], f"""1 launch requested
2 mono=1 {row}
3 mono=10002 {row}
4 mono=20003 {row.replace("delay=1", "delay=0")}
5 mono=30004 {row}
6 mono=40005 child start pid=10 audio=1
7 mono=40006 {row}
8 mono=60007 {row}
9 mono=60008 {cache}
10 mono=60009 {cache}/private
""")
        run, = inspect(archive)["launches"]
        self.assertEqual(run["web_deferral_span_ms"], 10001)
        self.assertNotIn("_web_deferred", run)
        self.assertEqual(run["last_pipeline_cache_check"],
                         dict(time_ms=9, size=1830120, previous=1527444, extra=True))
        self.assertNotIn("last_pipeline_cache_save", run)
        run, = summarize(["1 launch requested", "2 mono=1 gpu cache saved bytes=2049152",
                          "3 mono=2 gpu cache saved bytes=0", "4 mono=3 gpu cache saved bytes=268435457",
                          "5 mono=4 gpu cache saved bytes=33554432 private"])
        self.assertEqual(run["last_pipeline_cache_save"], dict(time_ms=2, size=2049152))
        self.assertNotIn("last_pipeline_cache_check", run)

    def test_large_pipeline_seed_is_separate_from_writes_and_driver_hits(self):
        first, second = summarize(["1 launch requested", "2 mono=1 gpu large saved bytes=206128",
            "3 mono=2 gpu large saved bytes=4194305", "4 launch requested",
            "5 mono=3 gpu large seed bytes=206128 accepted=1", "6 mono=4 gpu large seed bytes=0 accepted=1",
            "7 mono=5 gpu large seed bytes=50 accepted=1 private"])
        self.assertEqual(first["large_pipeline_save"], dict(time_ms=2, size=206128))
        self.assertEqual(second["large_pipeline_seed"], dict(time_ms=5, size=206128, accepted=True))
        self.assertNotIn("last_pipeline_cache_save", first)
        self.assertNotIn("large_pipeline_save", second)
        self.assertIsNone(second["longest_create_us"])

    def test_browser_workers_are_a_subset_and_old_retries_are_not_new_execs(self):
        first, last = summarize("""1 launch requested
2 mono=1 web workers live=2 measured=2 sumKiB=700000 largestKiB=610000 residualKiB=107244
3 mono=2 web workers live=1 measured=1 sumKiB=45000 largestKiB=45000 residualKiB=0
4 mono=3 web workers live=1 measured=2 sumKiB=800000 largestKiB=500000 residualKiB=1
5 mono=4 web workers live=2 measured=1 sumKiB=100 largestKiB=200 residualKiB=0
6 mono=5 web workers live=0 measured=0 sumKiB=0 largestKiB=0 residualKiB=1
7 mono=6 web workers live=1 measured=1 sumKiB=1 largestKiB=1 residualKiB=0 private
8 launch requested""".splitlines())
        self.assertEqual(first["web_survivor_holds"], 1)
        self.assertEqual(first["web_workers_peak_kib"], 700000)
        self.assertEqual(first["last_web_workers"], dict(time_ms=3, live=1, measured=1, sum_kib=45000,
                                                         largest_kib=45000, residual_kib=0))
        self.assertNotIn("guest_estimate_max_kib", first)
        self.assertNotIn("last_web_workers", last)

    def test_web_pressure_series_requires_room_coverage_and_continuous_demand(self):
        def held(at, interval=" interval=1"):
            return [
                f"1 mono={at} web workers live=2 measured=2 sumKiB=653736 largestKiB=623524 residualKiB=0{interval}",
                f"2 mono={at + 1} web pages=2 live=185 measured=185 estimatedKiB=4869148 room=1 delay=1 navigation=0",
                f"3 mono={at + 2} web overlap proxyEligible=0 navExcessKiB=707612 queueExcessKiB=543772"]

        def ready(interval):
            return [
                f"4 mono=12912 web workers live=1 measured=1 sumKiB=30212 largestKiB=30212 residualKiB=0{interval}",
                "5 mono=12912 web pages=0 live=183 measured=183 estimatedKiB=4228628 room=1 delay=0 navigation=0"]

        start = ["1 launch requested"]
        for interval in (" interval=1", ""):
            run, = summarize(start + held(0, interval) + held(10000, interval) + ready(interval))
            series = run["longest_web_pressure"]
            self.assertEqual(series["client_interval_known"], bool(interval))
            self.assertEqual((series["samples"], series["span_ms"]), (2, 10000))
            self.assertEqual(series["last"]["workers_kib"], 653736)
            self.assertEqual(series["last"]["queue_excess_kib"], 543772)
            self.assertEqual(series["over_queue_limit"], 2)
            self.assertEqual(series["next_undelayed"]["gap_ms"], 2911)
            self.assertEqual(series["next_undelayed"]["workers"], 1)
            self.assertNotIn("web_cooldowns", run)

        low = [s.replace("queueExcessKiB=543772", "queueExcessKiB=0") for s in held(0) + held(10000)]
        run, = summarize(start + low)
        self.assertEqual(run["longest_web_pressure"]["over_queue_limit"], 0)
        run, = summarize(start + held(0) + held(10000) + ready(" interval=2"))
        self.assertNotIn("next_undelayed", run["longest_web_pressure"])
        for boundary in ["web cooldown seconds=4 workerKiB=577104", "web headroom shortKiB=200",
                         "child start pid=9", "guest exec component=WindowServer",
                         "guest exit component=WindowServer pid=10 status=0", "guest exec component=Safari"]:
            run, = summarize(start + held(0) + ["3 mono=5 " + boundary] + held(10000))
            self.assertNotIn("longest_web_pressure", run)
        for other in (held(15001), held(10000, " interval=2"), held(10000, ""), held(10000)[1:],
                      held(10000)[:-1] + [held(10100)[-1]]):
            run, = summarize(start + held(0) + other)
            self.assertNotIn("longest_web_pressure", run)
        for old, new in [("measured=185", "measured=184"), ("room=1", "room=0"), ("pages=2", "pages=3"),
                         ("residualKiB=0", "residualKiB=107244"), ("interval=1", "interval=0"),
                         ("navExcessKiB=707612", "navExcessKiB=0"), ("mono=10001", "mono=9999")]:
            run, = summarize(start + held(0) + [s.replace(old, new) for s in held(10000)])
            self.assertNotIn("longest_web_pressure", run)

    def test_surface_trial_size_does_not_cross_launch_boundary(self):
        run, later = summarize("""1 launch requested
2 mono=1 surface trial capacityKiB=786432
3 mono=2 surface pool slots=219 allocatedKiB=616432 pid=283 topKiB=313800
4 mono=3 surface pool slots=219 allocatedKiB=786433 pid=283 topKiB=313800
5 launch requested
6 mono=1 surface trial capacityKiB=999999
7 mono=2 surface pool slots=219 allocatedKiB=616432 pid=283 topKiB=313800""".splitlines())
        self.assertEqual(run["surface_peak_kib"], 616432)
        self.assertNotIn("surface_peak_kib", later)

    def test_surface_creation_outcomes_are_cumulative_and_scoped(self):
        run, later = summarize("""1 launch requested
2 mono=1 surface creates noRoom=3 noPool=1 noSlot=1 noClient=0 noMapping=0
3 mono=2 surface creates noRoom=7 noPool=1 noSlot=1 noClient=0 noMapping=2
4 mono=3 surface creates noRoom=8 noPool=1 noSlot=1 noClient=0 noMapping=2 private
5 mono=4 surface creates noRoom=2147483648 noPool=1 noSlot=1 noClient=0 noMapping=2
6 launch requested
7 mono=6 surface creates noRoom=7 noPool=1 noSlot=1 noClient=0""".splitlines())
        self.assertEqual(run["last_surface_creates"], dict(time_ms=3, file_no_room=7, file_no_pool=1,
                         failed_slot=1, failed_client=0, failed_mapping=2))
        self.assertNotIn("last_surface_creates", later)

    def test_surface_allocations_separate_from_warnings(self):
        run, later = summarize("""1 launch requested
2 mono=1 surface pool slots=195 allocatedKiB=449776 pid=278 topKiB=326592
3 mono=2 surface pressure pid=278 soleKiB=326592 activeKiB=449776 subscribed=1 warned=1
4 mono=3 surface pressure pid=278 soleKiB=316592 activeKiB=420000 subscribed=1 warned=0
5 mono=4 surface pressure pid=278 soleKiB=326592 activeKiB=449776 subscribed=0 warned=1
6 mono=5 surface pool slots=9 allocatedKiB=31616 pid=101 topKiB=21728
7 mono=6 surface pool slots=195 allocatedKiB=524289 pid=278 topKiB=326592
8 mono=7 surface pressure pid=278 soleKiB=326592 activeKiB=449776 subscribed=1 warned=1 private
9 launch requested
10 mono=8 surface pressure pid=278 soleKiB=326592 activeKiB=449776 subscribed=0 warned=0""".splitlines())
        self.assertEqual(run["surface_warnings"], 1)
        self.assertEqual(run["last_surface_warning"]["time_ms"], 3)
        self.assertEqual(run["last_surface_pressure"]["time_ms"], 4)
        self.assertEqual(run["surface_peak_kib"], 449776)
        self.assertEqual(run["last_surface_pool"]["allocated_kib"], 31616)
        self.assertEqual(later["surface_warnings"], 0)
        self.assertNotIn("surface_peak_kib", later)

    def test_reaper_is_per_boot_and_numeric(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest subreaper errno=0
3 mono=2 guest orphan reaped pid=337 host=2846
4 mono=3 guest orphan reaped pid=1 host=123
5 mono=4 guest orphan reaped pid=12 host=123 private
6 launch requested
7 mono=6 guest subreaper errno=1
8 mono=7 guest subreaper errno=4096""".splitlines())
        self.assertEqual(first["subreaper_errno"], 0)
        self.assertEqual(first["last_orphan_reaped"], dict(time_ms=3, guest_pid=337, host_pid=2846))
        self.assertEqual(second["subreaper_errno"], 1)
        self.assertNotIn("last_orphan_reaped", second)

    def test_window_handoff_restart_and_proxy(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest proxy pid=201 host=10720 step=3 holds=0 ms=3456
3 mono=2 guest proxy pid=201 host=10720 step=5 holds=1 ms=1234
4 mono=3 guest proxy pid=201 host=10720 step=5 holds=1 ms=3500 private
5 mono=4 window handoff restarting
6 mono=5 child start pid=42
7 launch requested
8 mono=7 window handoff restart failed""".splitlines())
        self.assertEqual(first["window_restart_ms"], 4)
        self.assertNotIn("last_delayed_proxy", first)
        self.assertEqual(first["last_proxy_before_restart"], dict(time_ms=2, guest_pid=201, host_pid=10720,
                                                                 step=3, holds=0, delay_ms=3456))
        self.assertNotIn("window_restart_ms", second)
        self.assertNotIn("last_delayed_proxy", second)
        self.assertTrue(second["window_restart_failed"])

    def test_socket_service_decisions_are_separate_and_scoped(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest socket child=0 slotOk=1 live=172 measured=172 spareMiB=640
3 mono=2 guest socket child=1 slotOk=0 live=173 measured=172 spareMiB=600
4 mono=3 guest socket child=1 slotOk=1 live=173 measured=174 spareMiB=640
5 mono=4 guest socket child=0 slotOk=0 live=174 measured=174 spareMiB=0 private
6 launch requested
7 mono=6 guest socket child=0 slotOk=1 live=148 measured=148 spareMiB=640
8 mono=7 child start pid=42""".splitlines())
        slots = first["socket_service_slots"]
        self.assertTrue(slots["daemon"]["slot_granted"])
        self.assertFalse(slots["checker"]["slot_granted"])
        self.assertEqual(slots["checker"]["spare_mib"], 600)
        self.assertNotIn("socket_service_slots", second)

    def test_ui_slot_decision_is_scoped_and_numeric(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest ui kind=1 slotOk=0 denied=8 bound=0 live=189 measured=188 spareMiB=224
3 mono=2 guest ui kind=2 slotOk=1 denied=4 bound=1 live=189 measured=189 spareMiB=224
4 mono=3 guest ui kind=1 slotOk=1 denied=8 bound=0 live=189 measured=190 spareMiB=224
5 mono=4 guest ui kind=2 slotOk=0 denied=0 bound=1 live=189 measured=189 spareMiB=224 private
5 mono=4 guest ui kind=3 slotOk=1 denied=77 bound=1 live=174 measured=174 spareMiB=640
5 mono=4 guest ui kind=4 slotOk=0 denied=8 bound=0 live=175 measured=175 spareMiB=640
5 mono=4 guest ui kind=5 slotOk=1 denied=8 bound=1 live=176 measured=176 spareMiB=640
5 mono=4 guest ui kind=6 slotOk=0 denied=2 bound=1 live=176 measured=174 spareMiB=0
5 mono=4 guest ui kind=7 slotOk=1 denied=0 bound=1 live=176 measured=174 spareMiB=0
5 mono=4 guest ui kind=8 slotOk=1 denied=1 bound=1 live=179 measured=179 spareMiB=640
5 mono=4 guest ui kind=9 slotOk=0 denied=8 bound=0 live=181 measured=180 spareMiB=0
5 mono=4 guest ui kind=10 slotOk=1 denied=0 bound=1 live=176 measured=174 spareMiB=0
5 mono=4 guest ui kind=11 slotOk=1 denied=0 bound=1 live=176 measured=174 spareMiB=0
5 mono=4 guest ui kind=12 slotOk=0 denied=1 bound=0 live=172 measured=172 spareMiB=640
5 mono=4 guest ui kind=13 slotOk=0 denied=3 bound=1 live=173 measured=173 spareMiB=640
5 mono=4 guest ui kind=14 slotOk=1 denied=1 bound=0 live=182 measured=182 spareMiB=640
5 mono=4 guest ui kind=15 slotOk=1 denied=0 bound=1 live=176 measured=174 spareMiB=0
5 mono=4 guest provider loan slotOk=1 focused=0 uiRoom=1 budget=1
5 mono=4 guest provider loan slotOk=0 focused=0 uiRoom=1 budget=2
6 launch requested
7 mono=6 guest ui kind=1 slotOk=1 denied=0 bound=0 live=148 measured=148 spareMiB=640
8 mono=7 child start pid=42""".splitlines())
        decisions = first["ui_service_slots"]
        self.assertEqual(decisions["UIKitSystem"]["denials"], 8)
        self.assertFalse(decisions["UIKitSystem"]["slot_granted"])
        self.assertEqual(len(decisions), 14)
        self.assertTrue(decisions["csnameddatad"]["slot_granted"])
        self.assertTrue(decisions["contentlinkingd"]["bound"])
        self.assertFalse(decisions["adprivacyd"]["bound"])
        self.assertEqual(decisions["geod"]["denials"], 3)
        self.assertTrue(decisions["devicecheckd"]["bound"])
        self.assertEqual(first["last_provider_loan"], dict(time_ms=5, slot_granted=True, focused=False,
                                                        ui_room=True, budget_fits=True))
        self.assertTrue(decisions["CoreAuthentication.agent"]["bound"])
        self.assertTrue(decisions["SafariPlatformSupport.Helper"]["slot_granted"])
        self.assertEqual(decisions["SetStoreUpdateService"]["denials"], 8)
        self.assertEqual(decisions["mobiletimerd"]["denials"], 77)
        self.assertFalse(decisions["calaccessd"]["bound"])
        self.assertTrue(decisions["remindd"]["slot_granted"])
        self.assertFalse(decisions["communicationtrustd"]["slot_granted"])
        self.assertEqual(decisions["amsaccountsd"], dict(time_ms=3, slot_granted=True, denials=4,
                                                       bound=True, live=189, measured=189, spare_mib=224))
        self.assertNotIn("ui_service_slots", second)

    def test_budget_gap_is_scoped_and_numeric(self):
        first, second = summarize("""1 launch requested
2 mono=1 guest budget gap pid=4 host=24 code=6 missing=1
3 mono=2 guest budget gap pid=5 host=0 code=3 missing=1
4 mono=3 guest budget gap pid=4 host=22 code=2 missing=279
5 mono=4 guest budget gap pid=4 host=22 code=2 missing=5 private
6 launch requested
7 mono=6 guest budget gap pid=4 host=0 code=1 missing=2
8 mono=7 child start pid=42""".splitlines())
        self.assertEqual(first["last_budget_gap"], dict(time_ms=2, guest_pid=4, host_pid=24,
                                                       reason="expired", missing=1))
        self.assertNotIn("last_budget_gap", second)

    def test_proxy_outcomes_are_distinct_from_browser_launches(self):
        run, = summarize("""1 launch requested
2 mono=1 web proxy queued
3 mono=2 web xpcproxy expired
4 mono=3 web xpcproxy queued
5 mono=4 web xpcproxy released waitMs=3128
6 mono=5 web proxy released waitMs=10000
7 mono=6 web proxy released waitMs=1 private""".splitlines())
        self.assertEqual(run["web_proxy_queued"], 2)
        self.assertEqual(run["web_proxy_expired"], 1)
        self.assertEqual(run["web_proxy_released"], 1)
        self.assertEqual(run["last_web_proxy_wait_ms"], 3128)

    def test_web_overlap_eligibility_is_not_a_spawn_or_a_page_count(self):
        first, last = summarize("""1 launch requested
2 mono=1 web overlap proxyEligible=0 navExcessKiB=712768 queueExcessKiB=548928
3 mono=2 web overlap xpcproxyEligible=1 navExcessKiB=100 queueExcessKiB=0
4 mono=3 web overlap proxyEligible=0 navExcessKiB=0 queueExcessKiB=0
5 mono=4 web overlap proxyEligible=1 navExcessKiB=22 queueExcessKiB=1
6 mono=5 web overlap proxyEligible=0 navExcessKiB=0 queueExcessKiB=100
7 mono=6 web overlap proxyEligible=0 navExcessKiB=1 queueExcessKiB=0 private
8 launch requested""".splitlines())
        self.assertEqual(first["web_over_both_limits_samples"], 1)
        self.assertEqual(first["web_proxy_eligible_samples"], 1)
        self.assertEqual(first["web_other_hold_samples"], 1)
        self.assertEqual(first["last_web_overlap"], dict(time_ms=4, proxy_eligible=False,
                         navigation_excess_kib=0, queue_excess_kib=0))
        self.assertNotIn("web_deferrals", first)
        self.assertNotIn("last_web_overlap", last)

    def test_web_recovery_samples_do_not_count_as_starts_or_cross_launches(self):
        first, last = summarize("""1 launch requested
2 mono=1 web cooldown seconds=4 workerKiB=520764
3 mono=2 web headroom shortKiB=109112
4 mono=3 web backlog hold ageMs=1080000 lossMs=60785
5 mono=4 web backlog release
6 mono=5 web backlog release pid=313
7 mono=6 web cooldown seconds=5 workerKiB=520764
8 mono=7 web headroom shortKiB=-1
8 mono=7 web recovery fork lossMs=21556
8 mono=7 web recovery fork lossMs=21556 private
8 mono=7 web recovery fork lossMs=19999
8 mono=7 web recovery fork lossMs=60000
9 launch requested""".splitlines())
        self.assertEqual(first["web_cooldowns"], 1)
        self.assertEqual(first["last_web_cooldown"], dict(time_ms=2, seconds=4, worker_kib=520764))
        self.assertEqual(first["web_headroom_samples"], 1)
        self.assertEqual(first["last_web_shortfall_kib"], 109112)
        self.assertEqual(first["web_hold_samples"], 1)
        self.assertEqual(first["last_web_hold"], dict(time_ms=4, age_ms=1080000, loss_ms=60785))
        self.assertEqual(first["web_backlog_releases"], 1)
        self.assertEqual(first["web_recovery_forks"], 1)
        self.assertEqual(first["last_web_recovery_admission_ms"], 21556)
        self.assertNotIn("web_next_exec_max_gap_ms", first)
        self.assertFalse(any(k.startswith(("web_", "last_web_")) for k in last))

    def test_vulkan_before_launch_and_web_admission(self):
        archive = Archive()
        with ZipFile(archive, 'w') as z:
            z.writestr('manifest.json', json.dumps(dict(schema=1, logs=[BOTH[1]], lostBatches=0)))
            z.writestr(BOTH[1], """1 host started previous other
1 mono=1 vk12 loader=1.2.309
1 mono=1 vk12 ceiling=1.2
1 mono=1 vk12 subgroupWidth=64
1 mono=1 vk12 missingFeature=shaderStorageImageArrayNonUniformIndexing
1 mono=1 vk12 missingFeature=abc/private
1 mono=1 vk12 subgroupWidth=32/private
2 mono=1 vk12 instance=0
3 mono=2 vk12 api=1.2.309 driver=123 workgroup=512 attachments=8
3 mono=2 vk12 core13=0 groupSize=512,512,64
3 mono=2 vk12 core13=0 groupSize=512,512,64/private
3 mono=2 vk12 loader=1.2.309/private
4 mono=3 vk12 missing=VK_EXT_robustness2
4 mono=3 vk12 synchronization2=1
5 mono=4 vk12 bda=1 timeline=1 descriptors=1 runtimeArray=1 shaderInt64=0
6 mono=5 vk12 createDevice=0
7 mono=6 vk12 renderPassReadback=1
7 mono=6 vk12 renderPassSync2Readback=1
8 mono=7 vk12 missing=VK_EXT_secret/private
9 launch requested
10 mono=9 web pages=3 live=185 measured=185 estimatedKiB=4092124 room=1 delay=1 navigation=0
11 mono=10 web pages=3 live=185 measured=185 estimatedKiB=4092132 room=1 delay=0 navigation=1
12 mono=11 video decoder profile verified=1
13 mono=12 guest exec component=VTDecoderXPCService
14 mono=13 guest fault component=VTDecoderXPCService pid=319 signal=5 code=1
15 mono=14 OHOS panel nv12 samples=120 sparse=117
16 mono=15 OHOS panel nv12 samples=120 sparse=0
17 mono=16 OHOS panel nv12 samples=120 sparse=121
18 mono=17 OHOS panel nv12 samples=120 sparse=99/private
""")
        result = inspect(archive)
        self.assertEqual(len(result["graphics_checks"]), 13)
        self.assertEqual(result["graphics_checks"][0], dict(time_ms=1, result="loader=1.2.309"))
        self.assertEqual([item["result"] for item in result["graphics_checks"][1:4]], [
            "ceiling=1.2", "subgroupWidth=64", "missingFeature=shaderStorageImageArrayNonUniformIndexing"])
        self.assertEqual(result["graphics_checks"][6], dict(time_ms=3, result="core13=0 groupSize=512,512,64"))
        self.assertEqual(result["graphics_checks"][-1], dict(time_ms=7, result="renderPassSync2Readback=1"))
        run, = result["launches"]
        self.assertEqual(run["web_deferrals"], 1)
        self.assertEqual(run["web_navigation_attempts"], 1)
        self.assertEqual(run["guest_estimate_max_kib"], 4092132)
        self.assertEqual(run["last_guest_sample"], dict(time_ms=11, live=185, measured=185,
                                                       estimated_kib=4092132, source="web"))
        self.assertTrue(run["decoder_profile_verified"])
        self.assertEqual(run["decoder_starts"], 1)
        self.assertEqual(run["decoder_faults"], 1)
        self.assertEqual(run["nv12_sampled_uploads"], 240)
        self.assertEqual(run["nv12_sparse_uploads"], 117)
        self.assertNotIn("gpu_init", run)

    def test_reject_unexpected_entries_and_size(self):
        for name, size in [('../session.log', 1), ('session.log', LIMIT + 1)]:
            archive = Archive()
            with ZipFile(archive, 'w') as z:
                z.writestr("manifest.json", '{"schema":1,"logs":["session.log"]}')
                z.writestr(name, b'x' * size)
            with self.assertRaises(ValueError):
                inspect(archive)
