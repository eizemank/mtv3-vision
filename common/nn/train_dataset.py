#!/usr/bin/env python3
"""Train a model on a SeeSharp dataset version and export ONNX.

Started by the SeeSharp training UI (on the board/host) and by
train_server.py (on an external server). Can also be run by hand:

  python3 train_dataset.py --data datasets/<project>/versions/1 --out out/ \
      --epochs 50 --model yolo11n.pt

--data is a dataset version directory produced by the UI (or an unpacked
"dataset.tar" export): data.yaml, version.json, images/, labels/.
Progress is written to <out>/status.json after every epoch; results are
<out>/model.onnx, <out>/classes.txt and optionally <out>/model.rknn.

The version task selects the trainer:
  detect, segment  Ultralytics weights (--model yolo11n.pt, yolov8s.pt,
                   yolov5nu.pt, yolov9t.pt, yolo12n.pt, ...)
  classify         a classifier trained by the loop in this file
                   (--model simple_cnn, mobilenet_v3_small, mobilenet_v2,
                   resnet18, squeezenet1_1, shufflenet_v2_x1_0, efficientnet_b0)

Classifier contract (ClassifierProcessor / RKNN): input 1x3xSxS, RGB, x/255,
the region stretched to SxS; output logits. ImageNet mean/std of pretrained
backbones is a layer inside the exported model, so the device never needs it.
"""

import argparse
import json
import os
import random
import shutil
import subprocess
import sys
import traceback
from pathlib import Path

# torchvision backbones: (attribute holding the final layer, ...) is resolved in
# build_classifier(); all are ImageNet-pretrained and fine-tuned end to end.
TORCHVISION_CLASSIFIERS = ("mobilenet_v3_small", "mobilenet_v2", "resnet18",
                           "squeezenet1_1", "shufflenet_v2_x1_0", "efficientnet_b0")
CLASSIFIERS = ("simple_cnn",) + TORCHVISION_CLASSIFIERS
IMAGENET_MEAN = (0.485, 0.456, 0.406)
IMAGENET_STD = (0.229, 0.224, 0.225)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data", required=True, help="dataset version directory")
    parser.add_argument("--out", required=True, help="output/job directory")
    parser.add_argument("--epochs", type=int, default=50)
    parser.add_argument("--batch", type=int, default=8)
    parser.add_argument("--model", default="", help="pretrained weights or classifier name")
    parser.add_argument("--device", default="", help="device, e.g. 0 or cpu")
    parser.add_argument("--workers", type=int, default=2)
    parser.add_argument("--rknn-python", default="",
                        help="python of the RKNN Toolkit environment (RV1126 export)")
    parser.add_argument("--rknn-script", default="",
                        help="path to onnx2rknn_yolo.py (detect/segment)")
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

    def epoch(self, record):
        # Ultralytics reports the final validation of the best weights as one
        # more "epoch": keep it as the result of the last one
        record["epoch"] = min(record["epoch"], self.data["epochs"])
        history = self.data["history"]
        if history and history[-1]["epoch"] == record["epoch"]:
            history.pop()
        history.append(record)
        self.write(state="training", epoch=record["epoch"], metrics=record)


def number(value):
    try:
        value = float(value)
    except (TypeError, ValueError):
        return None
    return round(value, 5) if value == value else None  # NaN -> None


def run_rknn(args, script, out, images, image_size, status):
    """RKNN Toolkit 1.x lives in its own (python 3.6) environment."""
    status.write(state="converting")
    calibration = out / "rknn_calibration.txt"
    calibration.write_text("".join(f"{image.resolve()}\n" for image in images[:100]))
    command = [args.rknn_python, str(script), str(out / "model.onnx")]
    if not args.rknn_float:
        command.append(str(calibration))   # calibration list enables quantization
    subprocess.run(command + ["--output", str(out / "model.rknn"),
                              "--size", str(image_size)], check=True)


# ----------------------------------------------------------------- Ultralytics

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


def train_ultralytics(args, data, out, version, status):
    image_size = int(version.get("image_size", 640))
    augment = version.get("augment", {})
    segmentation = version.get("task", "detect") == "segment"
    weights = args.model or "yolo11n.pt"
    if segmentation and "-seg" not in weights:
        # contours are trained with the segmentation variant of the model
        weights = weights[:-3] + "-seg.pt" if weights.endswith(".pt") else weights

    from ultralytics import YOLO  # heavy import: after the first status write

    model = YOLO(weights)
    model.add_callback("on_fit_epoch_end", lambda trainer: status.epoch(epoch_record(trainer)))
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
    # RKNN Toolkit 1.x (MTV3) reads ONNX opset <= 11; OpenCV DNN keeps opset 12
    exported = Path(best.export(format="onnx", imgsz=image_size,
                                opset=11 if args.rknn_python else 12,
                                simplify=True, dynamic=False, nms=False))
    shutil.copy2(exported, out / "model.onnx")
    if args.rknn_python:
        script = args.rknn_script or (Path(__file__).resolve().parent.parent
                                      / "config" / "nn" / "onnx2rknn_yolo.py")
        run_rknn(args, script, out, sorted((data / "images" / "train").glob("*.jpg")),
                 image_size, status)
    shutil.rmtree(out / "run", ignore_errors=True)  # checkpoints are large


# ----------------------------------------------------------------- classifier

def build_classifier(name, class_count, image_size):
    """-> (network producing logits from an x/255 RGB tensor, pretrained flag)"""
    import torch
    from torch import nn

    if name == "simple_cnn":
        # "boring" operators only (Conv/BN/ReLU/AvgPool/Gemm): survives uint8
        # quantization on the RV1126 NPU; same network as simple_classifier.py
        if image_size % 8 != 0 or image_size < 16:
            raise ValueError("simple_cnn needs an input size that is a multiple of 8")

        def block(inputs, outputs):
            return nn.Sequential(nn.Conv2d(inputs, outputs, 3, stride=2, padding=1, bias=False),
                                 nn.BatchNorm2d(outputs), nn.ReLU(inplace=True))

        return nn.Sequential(block(3, 16), block(16, 32), block(32, 64),
                             nn.AvgPool2d(image_size // 8), nn.Flatten(1),
                             nn.Linear(64, class_count)), False

    if name not in TORCHVISION_CLASSIFIERS:
        raise ValueError(f"unknown classifier '{name}', expected one of: {', '.join(CLASSIFIERS)}")
    from torchvision import models

    pretrained = True
    try:
        network = getattr(models, name)(weights="DEFAULT")
    except Exception as error:  # no internet for the weights: train from scratch
        print(f"WARNING: pretrained weights for {name} are not available ({error}); "
              "training from scratch needs many more images", flush=True)
        network = getattr(models, name)(weights=None)
        pretrained = False
    if name == "resnet18" or name.startswith("shufflenet"):
        network.fc = nn.Linear(network.fc.in_features, class_count)
    elif name.startswith("squeezenet"):
        network.classifier[1] = nn.Conv2d(512, class_count, kernel_size=1)
        network.num_classes = class_count
    else:  # mobilenet_v2/v3, efficientnet: classifier ends with a Linear layer
        network.classifier[-1] = nn.Linear(network.classifier[-1].in_features, class_count)

    class Normalized(nn.Module):
        """ImageNet normalization as part of the model: the device feeds x/255."""

        def __init__(self, backbone):
            super().__init__()
            self.backbone = backbone
            self.register_buffer("mean", torch.tensor(IMAGENET_MEAN).view(1, 3, 1, 1))
            self.register_buffer("scale", (1.0 / torch.tensor(IMAGENET_STD)).view(1, 3, 1, 1))

        def forward(self, x):
            return self.backbone((x - self.mean) * self.scale)

    return Normalized(network), pretrained


def classifier_samples(folder):
    """images/<split>/<NNN>/*.jpg -> [(path, class index)]"""
    samples = []
    if folder.is_dir():
        for directory in sorted(folder.iterdir()):
            if directory.is_dir() and directory.name.isdigit():
                samples += [(path, int(directory.name))
                            for path in sorted(directory.glob("*.jpg"))]
    return samples


class Crops:
    """Map-style dataset; module level so DataLoader workers can pickle it."""

    def __init__(self, samples, transform):
        self.samples, self.transform = samples, transform

    def __len__(self):
        return len(self.samples)

    def __getitem__(self, index):
        from PIL import Image

        path, label = self.samples[index]
        with Image.open(path) as image:
            return self.transform(image.convert("RGB")), label


def train_classifier(args, data, out, version, status):
    import torch
    from torch import nn
    from torch.utils.data import DataLoader
    from torchvision import transforms

    classes = version.get("classes", [])
    image_size = int(version.get("image_size", 128))
    augment = version.get("augment", {})
    name = args.model or "mobilenet_v3_small"
    random.seed(0)
    torch.manual_seed(0)

    train_samples = classifier_samples(data / "images" / "train")
    valid_samples = classifier_samples(data / "images" / "val")
    if len({label for _, label in train_samples}) < 2:
        raise ValueError("the training part needs samples of at least two classes")

    steps = [transforms.Resize((image_size, image_size))]
    if augment.get("fliplr", True):
        steps.append(transforms.RandomHorizontalFlip())
    if augment.get("flipud", False):
        steps.append(transforms.RandomVerticalFlip())
    if float(augment.get("degrees", 0.0)) > 0:
        steps.append(transforms.RandomRotation(float(augment["degrees"])))
    steps.append(transforms.ColorJitter(brightness=float(augment.get("brightness", 0.4)),
                                        saturation=float(augment.get("saturation", 0.7))))
    steps.append(transforms.ToTensor())               # RGB, x/255: the device contract
    train_transform = transforms.Compose(steps)
    valid_transform = transforms.Compose([transforms.Resize((image_size, image_size)),
                                          transforms.ToTensor()])

    device = torch.device(
        ("cuda:" + args.device if args.device.isdigit() else args.device) if args.device
        else "cuda" if torch.cuda.is_available() else "cpu")
    batch = max(2, min(args.batch, len(train_samples)))   # BatchNorm needs 2+ samples
    train_loader = DataLoader(Crops(train_samples, train_transform), batch_size=batch,
                              shuffle=True, num_workers=args.workers,
                              drop_last=len(train_samples) % batch == 1)
    valid_loader = DataLoader(Crops(valid_samples, valid_transform), batch_size=batch,
                              num_workers=args.workers) if valid_samples else None

    network, pretrained = build_classifier(name, len(classes), image_size)
    network.to(device)
    print(f"classifier {name}: {len(classes)} classes, input {image_size}px, "
          f"{len(train_samples)} train / {len(valid_samples)} valid samples, "
          f"device {device}, pretrained {pretrained}", flush=True)
    optimizer = torch.optim.AdamW(network.parameters(), lr=5e-4 if pretrained else 1e-3,
                                  weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, max(1, args.epochs))
    criterion = nn.CrossEntropyLoss()

    def run(loader, training):
        network.train(training)
        loss_sum = correct = total = 0
        with torch.set_grad_enabled(training):
            for images, labels in loader:
                images, labels = images.to(device), labels.to(device)
                logits = network(images)
                loss = criterion(logits, labels)
                if training:
                    optimizer.zero_grad()
                    loss.backward()
                    optimizer.step()
                loss_sum += loss.item() * labels.size(0)
                correct += (logits.argmax(1) == labels).sum().item()
                total += labels.size(0)
        return loss_sum / max(1, total), correct / max(1, total)

    status.write(state="training")
    best_accuracy, best_state = -1.0, None
    for epoch in range(args.epochs):
        train_loss, train_accuracy = run(train_loader, True)
        scheduler.step()
        record = {"epoch": epoch + 1, "loss": number(train_loss),
                  "train_accuracy": number(train_accuracy)}
        accuracy = train_accuracy
        if valid_loader is not None:
            valid_loss, accuracy = run(valid_loader, False)
            record["val_loss"] = number(valid_loss)
        record["accuracy"] = number(accuracy)        # validation when there is one
        if accuracy >= best_accuracy:
            best_accuracy = accuracy
            best_state = {key: value.detach().cpu().clone()
                          for key, value in network.state_dict().items()}
        print(f"epoch {epoch + 1}/{args.epochs}  loss {train_loss:.4f}  "
              f"train acc {train_accuracy:.3f}  acc {accuracy:.3f}", flush=True)
        status.epoch(record)

    status.write(state="exporting")
    network.load_state_dict(best_state)
    network.cpu().eval()
    dummy = torch.zeros(1, 3, image_size, image_size)
    options = dict(opset_version=11, input_names=["images"], output_names=["logits"])
    try:    # the legacy exporter honours opset_version (RKNN Toolkit 1.x reads <= 11)
        torch.onnx.export(network, dummy, str(out / "model.onnx"), dynamo=False, **options)
    except TypeError:  # older torch without the dynamo argument
        torch.onnx.export(network, dummy, str(out / "model.onnx"), **options)
    if args.rknn_python:
        run_rknn(args, Path(__file__).resolve().parent / "onnx2rknn.py", out,
                 [path for path, _ in train_samples], image_size, status)


def main():
    args = parse_args()
    data = Path(args.data).resolve()
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    status = Status(out / "status.json", args.epochs)
    try:
        version = json.loads((data / "version.json").read_text())
        if version.get("task", "detect") == "classify":
            train_classifier(args, data, out, version, status)
        else:
            train_ultralytics(args, data, out, version, status)
        (out / "classes.txt").write_text(
            "".join(f"{name}\n" for name in version.get("classes", [])))
        status.write(state="done", rknn=bool(args.rknn_python))
        print(f"trained model: {out / 'model.onnx'}", flush=True)
    except Exception as error:  # the UI shows this message and the log
        traceback.print_exc()
        status.write(state="failed", message=f"{type(error).__name__}: {error}")
        sys.exit(1)


if __name__ == "__main__":
    main()
