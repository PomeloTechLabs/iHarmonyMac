import unittest

from vulkan_profiles import CEILING, SYNC, check_renderer
from verify_preview import check_preview_renderer


class VulkanProfiles(unittest.TestCase):
    image = b"extensions12 core13 " + b"".join(
        cmd + suffix + b"\0" for cmd in SYNC for suffix in (b"", b"KHR"))

    def test_automatic_and_opt_in_ceiling(self):
        self.assertFalse(check_renderer(self.image))
        self.assertFalse(check_renderer(self.image, allow_ceiling=True))
        self.assertTrue(check_renderer(self.image + CEILING, allow_ceiling=True))
        with self.assertRaisesRegex(ValueError, "diagnostics only"):
            check_renderer(self.image + CEILING)

    def test_either_route_missing_including_core_prefix_of_khr(self):
        for marker in [b"extensions12", b"core13"] + [
                cmd + suffix + b"\0" for cmd in SYNC for suffix in (b"", b"KHR")]:
            with self.subTest(marker=marker), self.assertRaisesRegex(ValueError, "Missing"):
                check_renderer(self.image.replace(marker, b""), allow_ceiling=True)

    def test_x90_probe_is_explicit_and_debug_only(self):
        host = b"vk12 ceiling=1.2"
        markers = b"x90 begin seq= x90 end seq="
        renderer = self.image + CEILING + markers
        check_preview_renderer(renderer, host, False, 115, True)
        check_preview_renderer(self.image, b"", False, 115)
        check_preview_renderer(self.image, b"", True, 115)
        for args in [(renderer, host, False, 115, False), (renderer, host, True, 115, True),
                     (renderer, host, False, 114, True), (renderer, b"", False, 115, True),
                     (self.image + markers, b"", False, 115, True),
                     (self.image + CEILING, host, False, 115, True),
                     (renderer, host + b"launchd trial=session", False, 115, True)]:
            with self.subTest(args=args), self.assertRaises(ValueError):
                check_preview_renderer(*args)
