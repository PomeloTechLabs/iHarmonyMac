"""Synthetic slide v5 metadata only, no Apple firmware required."""
import struct
import unittest

from check_pac_cache import count_mapping


class CacheTests(unittest.TestCase):
    def setUp(self):
        self.data = bytearray(3 * 4096)
        struct.pack_into("<III4xQHH", self.data, 8192, 5, 4096, 2, 0, 16, 0xffff)

    def counts(self):
        return count_mapping(self.data, 0, 8192, 8192, 28)

    def test_mixed_page(self):
        struct.pack_into("<QQQ", self.data, 16, 1 << 52, (1 << 63) | (1 << 52) | (1 << 50),
                         (1 << 63) | (1 << 51))
        self.assertEqual(self.counts(), dict(mappings=1, plain=1, auth_code=1, auth_data=1,
                                             address_diverse=1, auth_pages=1, auth_page_bytes=4096))

    def test_cross_page(self):
        struct.pack_into("<Q", self.data, 16, 511 << 52)
        with self.assertRaises(ValueError):
            self.counts()

    def test_invalid_input(self):
        for offset, value in ((8192, 4), (8192 + 24, 7), (8192 + 8, 3)):
            with self.subTest(offset=offset):
                data = self.data.copy()
                struct.pack_into("<H", data, offset, value)
                with self.assertRaises(ValueError):
                    count_mapping(data, 0, 8192, 8192, 28)
