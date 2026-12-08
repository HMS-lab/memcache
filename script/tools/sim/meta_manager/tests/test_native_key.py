# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
# Licensed under Mulan PSL v2. See the repository LICENSE file.

import pytest

from meta_manager_sim.simulation import _translate_key


# Namespaced, bare and Unicode keys match the old C++ translation byte for byte
@pytest.mark.parametrize(
    ("key", "model", "native_key"),
    [
        (
            "org:model-v2:42",
            "org:model-v2",
            "org:model_v2_42_tp_0_pp_0_"
            "1d0dc91c1d46b9f76cf998a6f4f9c5f990910980e2a88a3eebf79a095b3f0f69",
        ),
        (
            "bare",
            "",
            "_bare_tp_0_pp_0_"
            "1835f9b2b1ec83c7b40b6a9a361f7b8792802a2bc904d4ca9197ea7a06d04920",
        ),
        (
            "módèl-模型:block-42",
            "módèl-模型",
            "módèl_模型_block-42_tp_0_pp_0_"
            "7a8a5d36a553521548e663613c431dbffe6ba84d5c5ca1e1ed0c2d8870977f63",
        ),
    ],
)
def test_translation_preserves_native_key_and_model(
    key: str, model: str, native_key: str
) -> None:
    assert _translate_key(key) == (model, native_key)
