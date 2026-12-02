#!/usr/bin/env python3
"""Train a YOLO detector on a SeeSharp dataset version and export ONNX.

Started by the SeeSharp training UI (on the board/host) and by
train_server.py (on an external server). Can also be run by hand:

  python3 train_dataset.py --data datasets/<project>/versions/1 --out out/ \
      --epochs 50 --model yolo11n.pt

--data is a dataset version directory produced by the UI (or an unpacked
"dataset.tar" export): data.yaml, version.json, images/, labels/.
Progress is written to <out>/status.json after every epoch; results are
<out>/model.onnx, <out>/classes.txt and optionally <out>/model.rknn.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import traceback
from pathlib import Path


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", required=True, help="dataset version directory")
    parser.add_argument("--out", required=True, help="output/job directory")
    parser.add_argument("--epochs", type=int, default=50)
    parser.add_argument("--batch", type=int, default=8)
    parser.add_argument("--model", default="yolo11n.pt", help="pretrained weights")
    parser.add_argument("--device", default="", help="ultralytics device, e.g. 0 or cpu")
    parser.add_argument("--workers", type=int, default=2)
    parser.add_argument("--rknn-python", default="",
                        help="python of the RKNN Toolkit environment (RV1126 export)")
    parser.add_argument("--rknn-script", default="",
                        help="path to onnx2rknn_yolo.py")
    parser.add_argument("--rknn-float", action="store_true",
                        help="skip uint8 quantization of the RKNN model (slower on the "
                             "NPU; use if quantization degrades segmentation masks)")
    return parser.parse_args()


class Status:
    """status.json polled by the UI; written atomically."""

    def __init__(self, path, epochs):
        self.path = path
        self.data = {"state": "starting", "epoch": 0, "epochs": epochs,
                     "history": [], "metrics": {}, "message": "", "rknn": False}
        self.write()

    def write(self, **changes):
        self.data.update(changes)
        temporary = self.path.with_suffix(".json.tmp")
        temporary.write_text(json.dumps(self.data, ensure_ascii=False))
        os.replace(temporary, self.path)


def number(value):
    try:
        value = float(value)
    except (TypeError, ValueError):
        return None
    return round(value, 5) if value == value else None  # NaN -> None


def epoch_record(trainer):
    record = {"epoch": int(trainer.epoch) + 1}
    try:
        losses = trainer.label_loss_items(trainer.tloss, prefix="train")
        record["box_loss"] = number(losses.get("train/box_loss"))
        record["cls_loss"] = number(losses.get("train/cls_loss"))
        if "train/seg_loss" in losses:
            record["seg_loss"] = number(losses.get("train/seg_loss"))
    except Exception:  # loss layout differs between ultralytics releases
        pass
    metrics = getattr(trainer, "metrics", None) or {}
    for key, name in (("metrics/precision(B)", "precision"),
                      ("metrics/recall(B)", "recall"),
                      ("metrics/mAP50(B)", "map50"),
                      ("metrics/mAP50-95(B)", "map5095"),
                      ("metrics/mAP50(M)", "mask_map50"),        # segmentation only
                      ("metrics/mAP50-95(M)", "mask_map5095")):
        if key in metrics or "(M)" not in key:
            record[name] = number(metrics.get(key))
    return record


def convert_rknn(args, out, data, image_size, status):
    """RKNN Toolkit 1.x lives in its own (python 3.6) environment."""
    status.write(state="converting")
    images = sorted((data / "images" / "train").glob("*.jpg"))[:100]
    calibration = out / "rknn_calibration.txt"
    calibration.write_text("".join(f"{image.resolve()}\n" for image in images))
    script = args.rknn_script or str(
        Path(__file__).resolve().parent.parent / "config" / "nn" / "onnx2rknn_yolo.py")
    command = [args.rknn_python, script, str(out / "model.onnx")]
    if not args.rknn_float:
        command.append(str(calibration))   # calibration list enables quantization
    subprocess.run(command + ["--output", str(out / "model.rknn"),
                              "--size", str(image_size)], check=True)


def main():
    args = parse_args()
    data = Path(args.data).resolve()
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    status = Status(out / "status.json", args.epochs)
    try:
        version = json.loads((data / "version.json").read_text())
        image_size = int(version.get("image_size", 640))
        augment = version.get("augment", {})
        segmentation = version.get("task", "detect") == "segment"
        weights = args.model
        if segmentation and "-seg" not in weights:
            # contours are trained with the segmentation variant of the model
            weights = weights[:-3] + "-seg.pt" if weights.endswith(".pt") else weights

        from ultralytics import YOLO  # heavy import: after the first status write

        def on_epoch_end(trainer):
            record = epoch_record(trainer)
            status.data["history"].append(record)
            status.write(state="training", epoch=record["epoch"], metrics=record)

        model = YOLO(weights)
        model.add_callback("on_fit_epoch_end", on_epoch_end)
        status.write(state="training")
        model.train(
            data=str(data / "data.yaml"), epochs=args.epochs, imgsz=image_size,
            batch=args.batch, workers=args.workers, device=args.device or None,
            project=str(out), name="run", exist_ok=True, plots=False,
            fliplr=0.5 if augment.get("fliplr", True) else 0.0,
            flipud=0.5 if augment.get("flipud", False) else 0.0,
            degrees=float(augment.get("degrees", 0.0)),
            hsv_v=float(augment.get("brightness", 0.4)),
            hsv_s=float(augment.get("saturation", 0.7)),
            mosaic=1.0 if augment.get("mosaic", True) else 0.0)

        status.write(state="exporting")
        best = YOLO(str(model.trainer.best))
        exported = Path(best.export(format="onnx", imgsz=image_size, opset=12,
                                    simplify=True, dynamic=False, nms=False))
        shutil.copy2(exported, out / "model.onnx")
        (out / "classes.txt").write_text(
            "".join(f"{name}\n" for name in version.get("classes", [])))

        rknn = False
        if args.rknn_python:
            convert_rknn(args, out, data, image_size, status)
            rknn = True
        shutil.rmtree(out / "run", ignore_errors=True)  # checkpoints are large
        status.write(state="done", rknn=rknn)
        print(f"trained model: {out / 'model.onnx'}", flush=True)
    except Exception as error:  # the UI shows this message and the log
        traceback.print_exc()
        status.write(state="failed", message=f"{type(error).__name__}: {error}")
        sys.exit(1)


if __name__ == "__main__":
    main()
