# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes texgen/tests/double.onnx, the model texgenTests runs: every pixel twice a side.

A picture of any size, 3 channels in and out, no weights. What it makes of a whole picture is
known without it, so the test compares the generator's tiles with that, byte for byte.

    python tools/texgen/make_test_model.py        (needs the onnx package; the same bytes every run)
"""
import pathlib

import onnx
from onnx import TensorProto, helper

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT = ROOT / "texgen" / "tests" / "double.onnx"


def main():
    scales = helper.make_tensor("scales", TensorProto.FLOAT, [4], [1.0, 1.0, 2.0, 2.0])
    resize = helper.make_node(
        "Resize", ["input", "", "scales"], ["output"],
        mode="nearest", coordinate_transformation_mode="asymmetric", nearest_mode="floor")
    shape_in = [1, 3, "height", "width"]
    shape_out = [1, 3, "height2", "width2"]
    graph = helper.make_graph(
        [resize], "double",
        [helper.make_tensor_value_info("input", TensorProto.FLOAT, shape_in)],
        [helper.make_tensor_value_info("output", TensorProto.FLOAT, shape_out)],
        [scales])
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)], producer_name="texgen")
    model.ir_version = 8
    onnx.checker.check_model(model)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(model.SerializeToString(deterministic=True))
    print(f"{OUT}: {OUT.stat().st_size} bytes")


if __name__ == "__main__":
    main()
