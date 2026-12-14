# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

import unittest

from memcache_hybrid import MetaConfig


class TestMetaConfig(unittest.TestCase):
    # Both endpoints of the configured rotation size range are accepted.
    def test_rotation_file_size_accepts_range_endpoints(self):
        config = MetaConfig()
        for size_mb in (1, 500):
            with self.subTest(size_mb=size_mb):
                config.log_rotation_file_size = size_mb
                self.assertEqual(config.log_rotation_file_size, size_mb)

    # Out-of-range integers raise ValueError and preserve the previous size.
    def test_rotation_file_size_rejects_out_of_range_integers(self):
        config = MetaConfig()
        original_size = config.log_rotation_file_size
        for size_mb in (0, 501, 2048, 1 << 80):
            with self.subTest(size_mb=size_mb):
                with self.assertRaises(ValueError):
                    config.log_rotation_file_size = size_mb
                self.assertEqual(config.log_rotation_file_size, original_size)

    # Non-integer inputs preserve the conversion TypeError and leave the previous size unchanged.
    def test_rotation_file_size_preserves_type_error(self):
        config = MetaConfig()
        original_size = config.log_rotation_file_size
        for value in ("20", 1.5, None):
            with self.subTest(value=value):
                with self.assertRaises(TypeError):
                    config.log_rotation_file_size = value
                self.assertEqual(config.log_rotation_file_size, original_size)
