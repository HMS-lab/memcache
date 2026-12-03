#!/usr/bin/env python
# coding=utf-8
# Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Example for the numpy (2-D shape) overloads of the batch layered-data interfaces.

The numpy overloads require every key to have the same number of layers: the layer
count is taken from ``shape[1]`` of the 2-D arrays, and ``shape[0]`` must equal the
number of keys. Ragged (unequal-layer) data should use the nested-list overloads.
"""

import os
import time
import unittest
from enum import Enum

import numpy as np
import torch
import torch_npu

from memcache_hybrid import DistributedObjectStore
import acl

acl.init()
count, _ = acl.rt.get_device_count()
device_id = int(os.environ.get("MMC_DEVICE_ID", count - 1))
acl.rt.set_device(device_id)

NUM_LAYERS = 4
BLOCK_SIZE = 1024
BLOB_SIZE = NUM_LAYERS * BLOCK_SIZE
LEASE_REMOVE_WAIT_SECONDS = 1.0


class MmcDirect(Enum):
    COPY_L2G = 0
    COPY_G2L = 1
    COPY_G2H = 2
    COPY_H2G = 3
    COPY_AUTO = 9


class TestNumpyBatchLayers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.store = DistributedObjectStore()
        res = cls.store.init(device_id)
        print(f"object store init res: {res}")
        assert res == 0

    @classmethod
    def tearDownClass(cls):
        cls.store.close()
        print("object store destroyed")

    def _src_blocks(self, key_count, fill_base):
        blocks = []
        for k in range(key_count):
            layers = [
                torch.full((BLOCK_SIZE,), fill_value=fill_base + k * NUM_LAYERS + l, dtype=torch.uint8, device="npu")
                for l in range(NUM_LAYERS)
            ]
            blocks.append(layers)
        return blocks

    @staticmethod
    def _data_ptrs(blocks):
        return np.array([[layer.data_ptr() for layer in block] for block in blocks], dtype=np.int64)

    def test_numpy_batch_put_get_into_layers(self):
        keys = ["np-layer-0", "np-layer-1"]
        src_blocks = self._src_blocks(len(keys), 1)
        buffer_ptrs = self._data_ptrs(src_blocks)
        sizes = np.full((len(keys), NUM_LAYERS), BLOCK_SIZE, dtype=np.int64)

        torch.npu.current_stream().synchronize()
        put_ret = self.store.batch_put_from_layers(keys, buffer_ptrs, sizes, MmcDirect.COPY_AUTO.value)
        self.assertTrue(all(ret == 0 for ret in put_ret))
        torch.npu.current_stream().synchronize()

        dst_blocks = [
            [torch.zeros((BLOCK_SIZE,), dtype=torch.uint8, device="npu") for _ in range(NUM_LAYERS)] for _ in keys
        ]
        get_ret = self.store.batch_get_into_layers(keys, self._data_ptrs(dst_blocks), sizes, MmcDirect.COPY_AUTO.value)
        self.assertTrue(all(ret == 0 for ret in get_ret))

        torch.npu.current_stream().synchronize()
        print(src_blocks)
        print(dst_blocks)
        for k in range(len(keys)):
            for l in range(NUM_LAYERS):
                self.assertTrue(torch.equal(src_blocks[k][l], dst_blocks[k][l]))

    def test_numpy_batch_copy_layers(self):
        keys = ["np-copy-0", "np-copy-1"]
        total_sizes = [BLOB_SIZE] * len(keys)
        layer_sizes = [[BLOCK_SIZE] * NUM_LAYERS for _ in keys]

        gvas = self.store.batch_alloc(keys, total_sizes)
        for gva in gvas:
            self.assertNotEqual(gva, 0)

        src_blocks = self._src_blocks(len(keys), 10)
        torch.npu.current_stream().synchronize()
        write_ret = self.store.batch_copy_layers(
            gva_ptrs=np.array(gvas, dtype=np.int64),
            buffer_ptrs=self._data_ptrs(src_blocks),
            sizes=np.array(layer_sizes, dtype=np.int64),
            direct=MmcDirect.COPY_L2G.value,
        )
        self.assertEqual(write_ret, 0)

        self.assertEqual(self.store.batch_write_finish(keys=keys, res=[0] * len(keys)), [0] * len(keys))

        key_infos = self.store.batch_get_key_info(keys)
        read_gvas = [info.gva_list()[0] for info in key_infos]

        self.assertEqual(self.store.batch_add_lease(keys=keys), [0] * len(keys))

        dst_blocks = [
            [torch.zeros((BLOCK_SIZE,), dtype=torch.uint8, device="npu") for _ in range(NUM_LAYERS)] for _ in keys
        ]
        torch.npu.current_stream().synchronize()
        read_ret = self.store.batch_copy_layers(
            gva_ptrs=np.array(read_gvas, dtype=np.int64),
            buffer_ptrs=self._data_ptrs(dst_blocks),
            sizes=np.array(layer_sizes, dtype=np.int64),
            direct=MmcDirect.COPY_G2L.value,
        )
        self.assertEqual(read_ret, 0)

        torch.npu.current_stream().synchronize()
        print(src_blocks)
        print(dst_blocks)
        for k in range(len(keys)):
            for l in range(NUM_LAYERS):
                self.assertTrue(torch.equal(src_blocks[k][l], dst_blocks[k][l]))

        self.assertEqual(self.store.batch_remove_lease(keys=keys), 0)
        # batch_remove_lease is async; wait for the in-flight lease update to land before removing the key.
        time.sleep(LEASE_REMOVE_WAIT_SECONDS)
        self.store.remove_batch(keys)

    def test_flat_numpy_input_validation(self):
        keys = ["numpy_input_validation"]
        pointers = np.ones((1, 1), dtype=np.int64)
        sizes = np.ones(1, dtype=np.int64)

        expected = self.store.batch_get_into(keys, [], [1])
        self.assertEqual(len(expected), len(keys))
        self.assertNotEqual(expected, [0])
        self.assertEqual(self.store.batch_get_into(keys, pointers, sizes), expected)
        self.assertEqual(self.store.batch_get_into(keys, pointers.ravel()[:0], sizes), expected)
        self.assertEqual(self.store.batch_get_into(keys, pointers.ravel(), -sizes), expected)
        self.assertEqual(self.store.batch_copy(sizes, pointers, sizes), -1)

    def test_numpy_batch_copy_layers_input_validation(self):
        gvas = np.ones(1, dtype=np.int64)
        pointers = np.ones((1, 1), dtype=np.int64)
        self.assertEqual(self.store.batch_copy_layers(gvas, pointers, pointers[:, :0]), -1)
        self.assertEqual(self.store.batch_copy_layers(gvas, pointers, -pointers), -1)

    def test_numpy_batch_copy_flat(self):
        keys = ["np-flat-copy-0", "np-flat-copy-1"]
        total_sizes = [BLOB_SIZE] * len(keys)

        gvas = self.store.batch_alloc(keys, total_sizes)
        for gva in gvas:
            self.assertNotEqual(gva, 0)

        src_tensors = [
            torch.full((BLOB_SIZE,), fill_value=fill, dtype=torch.uint8, device="npu")
            for fill in range(1, len(keys) + 1)
        ]
        torch.npu.current_stream().synchronize()
        write_ret = self.store.batch_copy(
            gva_ptrs=np.array(gvas, dtype=np.int64),
            buffer_ptrs=np.array([t.data_ptr() for t in src_tensors], dtype=np.int64),
            sizes=np.array(total_sizes, dtype=np.int64),
            direct=MmcDirect.COPY_L2G.value,
        )
        self.assertEqual(write_ret, 0)

        self.assertEqual(self.store.batch_write_finish(keys=keys, res=[0] * len(keys)), [0] * len(keys))

        key_infos = self.store.batch_get_key_info(keys)
        read_gvas = [info.gva_list()[0] for info in key_infos]

        self.assertEqual(self.store.batch_add_lease(keys=keys), [0] * len(keys))

        dst_tensors = [torch.zeros((BLOB_SIZE,), dtype=torch.uint8, device="npu") for _ in keys]
        torch.npu.current_stream().synchronize()
        read_ret = self.store.batch_copy(
            gva_ptrs=np.array(read_gvas, dtype=np.int64),
            buffer_ptrs=np.array([t.data_ptr() for t in dst_tensors], dtype=np.int64),
            sizes=np.array(total_sizes, dtype=np.int64),
            direct=MmcDirect.COPY_G2L.value,
        )
        self.assertEqual(read_ret, 0)

        torch.npu.current_stream().synchronize()
        print(src_tensors)
        print(dst_tensors)
        for src, dst in zip(src_tensors, dst_tensors):
            self.assertTrue(torch.equal(src, dst))

        self.assertEqual(self.store.batch_remove_lease(keys=keys), 0)
        # batch_remove_lease is async; wait for the in-flight lease update to land before removing the key.
        time.sleep(LEASE_REMOVE_WAIT_SECONDS)
        self.store.remove_batch(keys)


if __name__ == "__main__":
    unittest.main()
