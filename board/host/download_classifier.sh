#!/bin/sh
# Installs the stock classifier: SqueezeNet 1.1 pretrained on ImageNet
# (1000 everyday classes, about 5 MB, runs in OpenCV DNN without PyTorch).
# It only gives the "classification" mode something to run out of the box;
# train your own classes in the training mode (/train).
#
# Usage: download_classifier.sh [DEST_DIR] [CONFIG_PATH]
# Files that are already present are not downloaded again.
set -eu

DEST_DIR="${1:-.}"
CONFIG_PATH="${2:-$DEST_DIR/config.json}"
MODEL_NAME="imagenet_squeezenet1.1.onnx"
LABELS_NAME="imagenet.names"
MODEL_URL="https://github.com/onnx/models/raw/main/validated/vision/classification/squeezenet/model/squeezenet1.1-7.onnx"
LABELS_URL="https://raw.githubusercontent.com/pytorch/hub/master/imagenet_classes.txt"
MODEL_SHA256="1eeff551a67ae8d565ca33b572fc4b66e3ef357b0eb2863bb9ff47a918cc4088"

MODELS_DIR="$DEST_DIR/models"
mkdir -p "$MODELS_DIR"

checksum() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1 | tr -d '\'
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

if [ ! -s "$MODELS_DIR/$MODEL_NAME" ]; then
    MODEL_PART="$MODELS_DIR/$MODEL_NAME.part"
    curl --fail --location --retry 1 --connect-timeout 8 \
        --output "$MODEL_PART" "$MODEL_URL"
    if [ "$(checksum "$MODEL_PART")" != "$MODEL_SHA256" ]; then
        echo "Downloaded classifier does not match the expected checksum" >&2
        rm -f "$MODEL_PART"
        exit 1
    fi
    mv "$MODEL_PART" "$MODELS_DIR/$MODEL_NAME"
fi
if [ ! -s "$MODELS_DIR/$LABELS_NAME" ]; then
    curl --fail --location --retry 1 --connect-timeout 8 \
        --output "$MODELS_DIR/$LABELS_NAME.part" "$LABELS_URL"
    mv "$MODELS_DIR/$LABELS_NAME.part" "$MODELS_DIR/$LABELS_NAME"
fi

PYTHON=python3
command -v "$PYTHON" >/dev/null 2>&1 || PYTHON=python
"$PYTHON" - "$CONFIG_PATH" "models/$MODEL_NAME" "models/$LABELS_NAME" <<'PY'
import json
import sys
from pathlib import Path

path = Path(sys.argv[1])
config = json.loads(path.read_text(encoding="utf-8"))
section = config.setdefault("classification", {})
# The region settings (region_mode, roi, blob ids, padding) and the NPU model stay as they are.
section.update({
    "model_onnx": sys.argv[2],
    "class_names_file": sys.argv[3],
    "class_names": [],
    "input_size": 224,
    "resize_size": 256,
    "center_crop": True,
    "swap_rb": True,
    "mean": [0.485, 0.456, 0.406],
    "std": [0.229, 0.224, 0.225],
})
path.write_text(json.dumps(config, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
PY

echo "Stock classifier (SqueezeNet 1.1, ImageNet) installed in $MODELS_DIR; classification config updated"
