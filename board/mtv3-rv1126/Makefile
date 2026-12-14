# MTV3 camera stack — кросс-сборка под RV1126 (buildroot SDK)
# Использование:  make            (демон)
#                 make rknn       (RGA+RKNN пример, нужны librga/librknn_api)
#                 make deploy     (копия на SD, путь поправить)

# путь к SDK: переменная окружения RV1126_SDK (в контейнере mtv3-rv1126-sdk задана),
# как в toolchain-rv1126.cmake; иначе каталог по умолчанию
SDK     ?= $(if $(RV1126_SDK),$(RV1126_SDK),$(HOME)/proj/rv1126_sdk_ai)
OUT     ?= $(SDK)/buildroot/output/rockchip_rv1126_rv1109_mtv3
CC      := $(OUT)/host/bin/arm-linux-gnueabihf-gcc
SYSROOT := $(OUT)/staging
YOLO_DIR ?= ../../common/models
YOLO_ONNX ?= $(YOLO_DIR)/yolo11n.onnx
YOLO_RKNN ?= $(YOLO_DIR)/yolo11n.rknn
# ONNX для RKNN Toolkit 1.x: opset <= 11. Файл из yolo-download (opset 19) годится только
# для OpenCV DNN; этот получают на хосте с Ultralytics:
#   yolo export model=yolo11n.pt format=onnx opset=11 imgsz=640 simplify=True
YOLO_RKNN_ONNX ?= $(YOLO_DIR)/yolo11n_opset11.onnx
RKNN_PYTHON ?= python3
# стандартный классификатор: SqueezeNet 1.1, ImageNet, вход 224, нормализация ImageNet
CLS_ONNX ?= $(YOLO_DIR)/imagenet_squeezenet1.1.onnx
CLS_RKNN ?= $(YOLO_DIR)/imagenet_squeezenet1.1.rknn

# если rkisp2-config.h не попал в sysroot — локальная копия ТОЛЬКО этого
# заголовка (весь kernel/include/uapi в -I нельзя: его videodev2.h тянет
# linux/compiler.h, которого нет в юзерспейсе)
NEED_INC := $(shell test -f $(SYSROOT)/usr/include/linux/rkisp2-config.h || echo yes)
UAPI     := $(if $(NEED_INC),-Iinc)

CFLAGS  := -O2 -Wall $(UAPI)
LDLIBS  := -lm

all: mtv3_cam_daemon

inc/linux/rkisp2-config.h:
	mkdir -p inc/linux
	cp $(SDK)/kernel/include/uapi/linux/rkisp2-config.h $@

mtv3_cam_daemon: mtv3_cam_daemon.c camera_controls.h $(if $(NEED_INC),inc/linux/rkisp2-config.h)
	$(CC) $(CFLAGS) -pthread -o $@ $< $(LDLIBS)

# отладочный MJPEG-сервер (кадры от mainCV --dump по RNDIS)
httpd: mtv3_httpd
mtv3_httpd: mtv3_httpd.c
	$(CC) -O2 -Wall -o $@ $<

# librknn_api: staging этой сборки (BR2_PACKAGE_RKNPU=y, Firefly SDK) либо старое
# дерево buildroot/output (не в output/rockchip_*):
RKNN_SYS ?= $(if $(wildcard $(SYSROOT)/usr/lib/librknn_api.so),$(SYSROOT),$(SDK)/buildroot/output/host/arm-buildroot-linux-gnueabihf/sysroot)

rknn: mtv3_rga_rknn
mtv3_rga_rknn: mtv3_rga_rknn.c
	$(CC) $(CFLAGS) -I$(RKNN_SYS)/usr/include/rknn \
		-o $@ $< -lrga $(RKNN_SYS)/usr/lib/librknn_api.so -lpthread -ldl $(LDLIBS)

# Use the rknn_api demo model. The rkmedia example has a different binary
# under the same name.
SSD_DEMO ?= $(SDK)/external/rknpu/rknn/rknn_api/examples/rknn_ssd_demo/model
SSD_DIR ?= ../../common/models/ssd
.PHONY: ssd-assets
ssd-assets:
	mkdir -p "$(SSD_DIR)"
	cd "$(SSD_DEMO)" && test -s ssd_inception_v2_rv1109_rv1126.rknn
	install -m 0644 "$(SSD_DEMO)/ssd_inception_v2_rv1109_rv1126.rknn" \
		"$(SSD_DEMO)/box_priors.txt" "$(SSD_DEMO)/coco_labels_list.txt" "$(SSD_DIR)/"

.PHONY: yolo-download yolo-rknn classifier-download classifier-rknn models-rknn
yolo-download:
	sh ./download_yolo11n.sh $(YOLO_DIR)

yolo-rknn: $(YOLO_RKNN_ONNX)
	@test -n "$(DATASET)" || (echo "Usage: make yolo-rknn DATASET=/path/to/dataset.txt" >&2; exit 1)
	$(RKNN_PYTHON) ../../common/config/nn/onnx2rknn_yolo.py \
		$(YOLO_RKNN_ONNX) $(DATASET) --size 640 --output $(YOLO_RKNN)

$(YOLO_ONNX):
	$(MAKE) yolo-download

$(YOLO_RKNN_ONNX):
	@echo "$@ is missing: export it on a host with Ultralytics:" >&2
	@echo "  yolo export model=yolo11n.pt format=onnx opset=11 imgsz=640 simplify=True" >&2
	@exit 1

# DATASET для обеих моделей необязателен: без него модель не квантуется (fp16) и
# работает на NPU заметно медленнее. yolo-rknn выше DATASET требует.
classifier-download:
	sh ./download_classifier.sh $(YOLO_DIR)

classifier-rknn: $(CLS_ONNX)
	$(RKNN_PYTHON) ../../common/nn/onnx2rknn.py $(CLS_ONNX) $(DATASET) --size 224 \
		--mean 0.485,0.456,0.406 --std 0.229,0.224,0.225 --output $(CLS_RKNN)

$(CLS_ONNX):
	$(MAKE) classifier-download

# обе стандартные модели для rootfs (post-build берёт их из common/models)
models-rknn: $(YOLO_RKNN_ONNX) classifier-rknn
	$(RKNN_PYTHON) ../../common/config/nn/onnx2rknn_yolo.py \
		$(YOLO_RKNN_ONNX) $(DATASET) --size 640 --output $(YOLO_RKNN)

SDCARD ?= /media/$(USER)/USD
deploy: all
	cp mtv3_cam_daemon init_mp.sh mtv3_network.sh mtv3_usb_gadget.sh S60mtv3 $(SDCARD)/
	chmod +x $(SDCARD)/init_mp.sh $(SDCARD)/mtv3_network.sh $(SDCARD)/mtv3_usb_gadget.sh $(SDCARD)/S60mtv3
	sync

clean:
	rm -f mtv3_cam_daemon mtv3_rga_rknn
