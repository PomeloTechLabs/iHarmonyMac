import unittest

from drag_stages import analyze, writer_report


def sample(swap, serial, start, *, down=85, pre=1):
    # start and pre are in ms. The kernel reports nanoseconds.
    first = start * 1000000
    return (f"macOS drag frame pid 7 down {down} move 3 swap {swap} surface 7 ns "
            f"{first-500000} {first} {first+10} {first+50} {first+5000000} "
            f"{first+6000000} begin {first-pre*1000000} panel 10 4000000 0 5 {serial}")


def gesture(down=85):
    return (f"macOS drag pid 7 down {down} first 91 last 120 up 131 moves 5 "
            "gap 12 peak 1 lost 0 disconnect 0 swaps 2")


class TestDragStages(unittest.TestCase):
    def test_overlap_pre_and_count(self):
        a, b = sample(2, 21, 100), sample(5, 22, 120)
        result = analyze([b, a, a, gesture(), gesture(), "macOS drag main pid 7 down 85 first 91 up 131 cpu_us 12000",
                          "macOS drag gap pid 7 down 85 swap 5 previous 2 ns 13000000 7000000",
                          "macOS drag sync down 85 swap 5 waits 0 signals 1 video 0 desktop 0"])
        self.assertEqual(result["paired"], 1)
        self.assertEqual(result["ms"]["pre"]["mean"], 13)
        self.assertEqual(result["ms"]["pre_cpu"]["mean"], 7)
        self.assertEqual(result["ms"]["interval"]["mean"], 20)
        self.assertEqual(result["cpu_ms_per_swap"], 6)
        self.assertEqual(result["swaps_per_second"], 50)
        self.assertEqual(result["sync_waits_signals_video_desktop"], {"0/1/0/0": 1})

    def test_discontinuous_or_readback(self):
        with self.assertRaises(ValueError):
            analyze([gesture(), sample(1, 0, 100), sample(2, 1, 110), sample(3, 4, 120)])

    def test_signed_overlap_and_warmup(self):
        result = analyze([gesture(60), gesture(), sample(1, 42, 100), sample(2, 43, 105)], 1, 1)
        self.assertEqual(result["overlapped"], 1)
        self.assertEqual(result["ms"]["pre"]["mean"], -2)
        self.assertIsNone(result["cpu_ms_per_swap"])
        self.assertIsNone(result["ms"]["pre_cpu"])

    def test_writer_selection_and_duplicates(self):
        line = ("12-26 09:07:33.000 a present shown late, its last writer to finish, "
                "its GPU run not known, the present's take 2000, the buffer's first sight 1000, "
                "its walk 1500, its commit 2500, its completion 7700")
        report = writer_report([line, line, line.replace("33.000", "58.000")],
                               "12-26 09:07:30.000", "12-26 09:07:53.000")
        self.assertEqual(report["counts"]["writer"], 1)
        self.assertEqual(report["counts"]["gpu_unknown"], 1)
        self.assertEqual(report["ms"]["commit_post"]["mean"], 5.2)

    def test_incomplete_or_mixed_session(self):
        with self.assertRaises(ValueError):
            analyze([gesture()], expected=12)
        with self.assertRaises(ValueError):
            analyze([gesture(), gesture(90).replace("pid 7", "pid 8")])
        with self.assertRaises(ValueError):
            analyze([gesture().replace("disconnect 0", "disconnect 1")])


if __name__ == "__main__":
    unittest.main()
