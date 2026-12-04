#!/bin/sh
# Стандартный классификатор для MTV3: SqueezeNet 1.1, обученный на ImageNet
# (1000 бытовых классов, около 5 МБ), и список имён классов. Это та же модель,
# что board/host/download_classifier.sh ставит в хостовую сборку; для модуля её
# затем конвертируют в RKNN: make classifier-rknn.
#
# Usage: download_classifier.sh [DEST_DIR]
# Уже скачанные файлы повторно не загружаются.
set -eu

DEST_DIR="${1:-../../common/models}"
MODEL_URL="https://github.com/onnx/models/raw/main/validated/vision/classification/squeezenet/model/squeezenet1.1-7.onnx"
MODEL_SHA256="1eeff551a67ae8d565ca33b572fc4b66e3ef357b0eb2863bb9ff47a918cc4088"
LABELS_URL="https://raw.githubusercontent.com/pytorch/hub/master/imagenet_classes.txt"

mkdir -p "$DEST_DIR"
MODEL="$DEST_DIR/imagenet_squeezenet1.1.onnx"
LABELS="$DEST_DIR/imagenet.names"

if [ ! -s "$MODEL" ]; then
    curl --fail --location --retry 3 --connect-timeout 20 --output "$MODEL.part" "$MODEL_URL"
    echo "$MODEL_SHA256  $MODEL.part" | sha256sum -c -
    mv "$MODEL.part" "$MODEL"
fi
if [ ! -s "$LABELS" ]; then
    curl --fail --location --retry 3 --connect-timeout 20 --output "$LABELS.part" "$LABELS_URL"
    mv "$LABELS.part" "$LABELS"
fi

echo "Downloaded $MODEL and $LABELS"
