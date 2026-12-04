#!/usr/bin/env python3
"""onnx2rknn.py — конвертация simple_classifier.onnx -> .rknn (rknn-toolkit 1.6.1).

Запуск в окружении toolkit (conda rknn, python 3.6, AVX обязателен):
    python onnx2rknn.py ../models/simple_classifier.onnx dataset.txt
    python onnx2rknn.py ../models/simple_classifier.onnx    # без квантования
    python onnx2rknn.py model.onnx dataset.txt --output model.rknn --size 128
(--output/--size передаёт train_dataset.py для классификаторов режима обучения)
    python onnx2rknn.py squeezenet.onnx --size 224 \
        --mean 0.485,0.456,0.406 --std 0.229,0.224,0.225
(--mean/--std — нормализация модели в долях единицы, как classification.mean/std в
config.json; нужна моделям, обученным на ImageNet без встроенной нормализации)

dataset.txt — по одному пути к jpg/png на строку (50-200 реальных кадров с
камеры). Кадры из nv12-дампов демона:
    ffmpeg -f rawvideo -pix_fmt nv12 -s 1056x784 -i cam.nv12 q_%03d.jpg
    ls $PWD/q_*.jpg > dataset.txt

Контракт препроцессинга (совпадает с обучением и инференсом движков):
  RGB, x/255 -> channel_mean_value '0 0 0 255', reorder_channel '0 1 2'.
  С --mean/--std: (x/255 - mean)/std -> mean_values = mean*255, std_values = std*255.
На борту вход подаётся uint8 RGB NHWC как есть (нормализация зашита в модель).
"""

import sys

from rknn.api import RKNN


def main():
    arguments = sys.argv[1:]
    options = {}
    for name in ("--output", "--size", "--mean", "--std"):
        if name in arguments:
            position = arguments.index(name)
            options[name] = arguments[position + 1]
            del arguments[position:position + 2]
    if not arguments:
        print(__doc__)
        sys.exit(1)
    onnx = arguments[0]
    dataset = arguments[1] if len(arguments) > 1 else None
    out = options.get("--output") or onnx.rsplit(".", 1)[0] + ".rknn"
    size = int(options.get("--size", 64))

    def triple(name, default):
        values = [float(value) * 255.0 for value in options.get(name, default).split(",")]
        if len(values) != 3 or (name == "--std" and min(values) <= 0):
            sys.exit(name + " takes three comma-separated values, e.g. 0.485,0.456,0.406")
        return values

    rknn = RKNN(verbose=False)
    rknn.config(
        mean_values=[triple("--mean", "0,0,0")],   # по умолчанию (x - 0)/255
        std_values=[triple("--std", "1,1,1")],
        reorder_channel="0 1 2",          # вход уже RGB — не переставлять
        target_platform=["rv1126"],       # без этого rknn_init -13 на борту!
        quantized_dtype="asymmetric_quantized-u8",
    )

    if rknn.load_onnx(model=onnx) != 0:
        sys.exit("load_onnx failed")

    if dataset:
        ret = rknn.build(do_quantization=True, dataset=dataset)
    else:
        ret = rknn.build(do_quantization=False)
        print("WARN: без квантования (fp16) — медленнее на NPU; дайте dataset.txt")
    if ret != 0:
        sys.exit("build failed")

    if rknn.export_rknn(out) != 0:
        sys.exit("export failed")
    print("saved:", out)

    # быстрый smoke-тест на симуляторе
    import numpy as np
    if rknn.init_runtime() == 0:
        fake = np.random.randint(0, 255, (size, size, 3), dtype=np.uint8)
        outs = rknn.inference(inputs=[fake])
        print("sim ok, out shape:", [o.shape for o in outs])
    rknn.release()


if __name__ == "__main__":
    main()
