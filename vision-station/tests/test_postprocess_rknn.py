"""decode_rknn_outputs 的合成 9 输出测试。"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "app"))

from postprocess import decode_rknn_outputs


def make_outputs():
    outputs = []
    for grid in (80, 40, 20):
        outputs.extend([
            np.zeros((1, 64, grid, grid), dtype=np.float32),
            np.zeros((1, 80, grid, grid), dtype=np.float32),
            np.zeros((1, 1, grid, grid), dtype=np.float32),
        ])

    # stride=32, grid 中心 (10, 10) -> letterbox 坐标中心 (336, 336)。
    # 四条边的 DFL 期望距离依次设为 l=2, t=3, r=4, b=5 grid。
    reg = outputs[6]
    reg[:] = -100.0
    for side, distance in enumerate((2, 3, 4, 5)):
        reg[0, side * 16 + distance, 10, 10] = 0.0
    outputs[7][0, 0, 10, 10] = 0.9       # person
    outputs[8][0, 0, 10, 10] = 0.9       # score_sum
    return outputs


def test_decode_rknn_outputs_single_person():
    dets = decode_rknn_outputs(make_outputs(), 640, 640, conf_thresh=0.25)
    assert len(dets) == 1, dets
    d = dets[0]
    assert d.label == "person"
    assert abs(d.score - 0.9) < 1e-6
    assert abs(d.x1 - 272) < 1e-3
    assert abs(d.y1 - 240) < 1e-3
    assert abs(d.x2 - 464) < 1e-3
    assert abs(d.y2 - 496) < 1e-3


def test_decode_rknn_outputs_rejects_wrong_count():
    try:
        decode_rknn_outputs(make_outputs()[:8], 640, 640)
    except ValueError:
        return
    raise AssertionError("8 个输出应被拒绝")


if __name__ == "__main__":
    test_decode_rknn_outputs_single_person()
    test_decode_rknn_outputs_rejects_wrong_count()
    print("test_postprocess_rknn:全部通过")
