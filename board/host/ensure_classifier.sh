#!/bin/sh
# Makes sure the "classification" mode has a model to load: when the file named
# by classification.model_onnx is missing, installs the stock classifier
# (see download_classifier.sh). A classifier you trained and deployed is left alone.
#
# Usage: ensure_classifier.sh BUILD_DIR
set -eu

BUILD=$1
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

if python3 - "$BUILD" <<'PY'
import json
import sys
from pathlib import Path

build = Path(sys.argv[1])
try:
    section = json.loads((build / "config.json").read_text(encoding="utf-8")).get("classification", {})
except (OSError, ValueError):
    sys.exit(0)  # no readable config: nothing to fix here
model = Path(section.get("model_onnx", "simple_classifier.onnx"))
sys.exit(0 if (model if model.is_absolute() else build / model).is_file() else 1)
PY
then
    exit 0
fi

# Reuse a copy from another build directory before going to the network
for source_dir in \
    "$HOME/.cache/seesharp/build-host-ui" \
    "$HOME/.cache/seesharp/build-host-camera"
do
    [ "$source_dir" = "$BUILD" ] && continue
    if [ -s "$source_dir/models/imagenet_squeezenet1.1.onnx" ] && [ -s "$source_dir/models/imagenet.names" ]; then
        mkdir -p "$BUILD/models"
        cp "$source_dir/models/imagenet_squeezenet1.1.onnx" "$source_dir/models/imagenet.names" "$BUILD/models/"
        break
    fi
done

if ! command -v curl >/dev/null 2>&1; then
    echo "Warning: curl is missing, the stock classifier was not installed (sudo apt install -y curl)." >&2
    exit 0
fi
sh "$HERE/download_classifier.sh" "$BUILD" "$BUILD/config.json" || {
    echo "Warning: the stock classifier was not installed (no network?)." >&2
    echo "The classification mode needs a model: rerun the launcher online or train one in /train." >&2
}
