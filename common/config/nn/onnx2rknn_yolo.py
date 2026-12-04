#!/usr/bin/env python3
"""Convert a single-output YOLO ONNX model for the RV1126 NPU.

Run inside the RKNN Toolkit 1.6.1 environment:
  python onnx2rknn_yolo.py yolo11n.onnx dataset.txt --size 640
  python onnx2rknn_yolo.py yolov5n.onnx dataset.txt --size 640

The exported model must return decoded boxes in one tensor:
  YOLOv8/11: [1, 4 + classes, predictions]
  YOLOv5:    [1, predictions, 5 + classes]
Segmentation models (YOLOv8/11-seg) add 32 mask coefficients per prediction
and a second tensor with mask prototypes [1, 32, size/4, size/4].

dataset.txt contains one calibration image path per line. The application sends
uint8 RGB NHWC input; normalization by 255 is embedded into the RKNN model.
"""

import argparse
import os
import sys

import numpy as np
from rknn.api import RKNN


def require_avx():
    cpuinfo = "/proc/cpuinfo"
    if not os.path.exists(cpuinfo):
        return
    with open(cpuinfo, "r") as stream:
        flags = stream.read().lower().split()
    if "avx" not in flags:
        sys.exit(
            "RKNN Toolkit requires AVX, but AVX is not exposed to this Linux "
            "environment. Enable host CPU passthrough/disable CPU compatibility "
            "mode in the hypervisor, or run conversion on another x86-64 host."
        )


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("onnx", help="source ONNX model")
    parser.add_argument("dataset", nargs="?", help="quantization image list")
    parser.add_argument("--output", help="output .rknn path")
    parser.add_argument("--size", type=int, default=640, help="square input size")
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument(
        "--check-runtime",
        action="store_true",
        help="run the x86 RKNN simulator after export (requires a compatible CPU)",
    )
    return parser.parse_args()


def prepare_onnx(path, output):
    """RKNN Toolkit 1.6.1 reads ONNX opset <= 11 and cannot import the two Slice
    nodes of the YOLO box decoder (lt, rb = distance.chunk(2)): they are replaced
    by one equivalent Split. Returns the path of the model to load."""
    import onnx
    from onnx import helper, numpy_helper

    model = onnx.load(path)
    opset = max(item.version for item in model.opset_import if item.domain in ("", "ai.onnx"))
    if opset > 11:
        sys.exit(
            "ONNX opset {} is not supported by RKNN Toolkit 1.x (<= 11). Export the "
            "model again, e.g.: yolo export model=yolo11n.pt format=onnx opset=11 "
            "imgsz=640 simplify=True".format(opset))
    graph = model.graph
    constants = {item.name: numpy_helper.to_array(item) for item in graph.initializer}
    for node in graph.node:
        if node.op_type == "Constant":
            constants[node.output[0]] = numpy_helper.to_array(node.attribute[0].t)

    def bounds(node):
        values = [constants.get(name) for name in node.input[1:4]]
        if len(values) != 3 or any(value is None or value.size != 1 for value in values):
            return None
        return tuple(int(value.ravel()[0]) for value in values)   # start, end, axis

    by_input = {}
    for node in graph.node:
        if node.op_type == "Slice" and bounds(node) is not None:
            by_input.setdefault(node.input[0], []).append(node)
    replaced = 0
    for source, nodes in by_input.items():
        if len(nodes) != 2:
            continue
        first, second = sorted(nodes, key=lambda node: bounds(node)[0])
        (start1, end1, axis1), (start2, end2, axis2) = bounds(first), bounds(second)
        half = end1
        if not (axis1 == axis2 and start1 == 0 and start2 == half and half > 0 and end2 >= 2 * half):
            continue
        split = helper.make_node("Split", [source], [first.output[0], second.output[0]],
                                 name=first.name + "_split", axis=axis1, split=[half, half])
        position = min(list(graph.node).index(first), list(graph.node).index(second))
        graph.node.remove(first)
        graph.node.remove(second)
        graph.node.insert(position, split)
        replaced += 1
    if not replaced:
        return path
    prepared = os.path.splitext(output)[0] + ".rknn-input.onnx"
    onnx.save(model, prepared)
    print("replaced {} Slice pair(s) with Split: {}".format(replaced, prepared), flush=True)
    return prepared


def main():
    args = parse_args()
    require_avx()
    output = args.output or os.path.splitext(args.onnx)[0] + ".rknn"
    print("[1/4] configuring RKNN", flush=True)
    rknn = RKNN(verbose=args.verbose)
    result = rknn.config(
        channel_mean_value="0 0 0 255",
        reorder_channel="0 1 2",
        target_platform=["rv1126"],
        quantized_dtype="asymmetric_quantized-u8",
    )
    if result != 0:
        sys.exit("rknn.config failed: {}".format(result))
    print("[2/4] loading ONNX: {}".format(args.onnx), flush=True)
    prepared = prepare_onnx(args.onnx, output)
    if rknn.load_onnx(model=prepared) != 0:
        sys.exit("load_onnx failed")
    if prepared != args.onnx:
        os.remove(prepared)
    print("[3/4] building{}".format(
        " with quantization" if args.dataset is not None else ""), flush=True)
    if args.dataset is not None:
        result = rknn.build(do_quantization=True, dataset=args.dataset)
    else:
        # dataset=None тулкит 1.6.1 не принимает (AssertionError в load_input_meta)
        result = rknn.build(do_quantization=False)
    if result != 0:
        sys.exit("build failed: {}".format(result))
    if args.dataset is None:
        print("WARN: model is not quantized; NPU inference will be slower")
    print("[4/4] exporting RKNN: {}".format(output), flush=True)
    if rknn.export_rknn(output) != 0:
        sys.exit("export_rknn failed")
    print("saved:", output, flush=True)

    if args.check_runtime and rknn.init_runtime() == 0:
        image = np.random.randint(0, 256, (args.size, args.size, 3),
                                  dtype=np.uint8)
        outputs = rknn.inference(inputs=[image])
        print("simulator output shapes:", [item.shape for item in outputs])
        if len(outputs) not in (1, 2):
            sys.exit("SeeSharp RKNN YOLO requires one output tensor (detection) "
                     "or two (segmentation: predictions + mask prototypes)")
    rknn.release()


if __name__ == "__main__":
    main()
