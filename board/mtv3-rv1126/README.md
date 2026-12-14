# MTV3 (RV1126) — портирование SeeSharp (C++) на модуль

Экспериментальный режим описан в [Две OV13850 и прямой захват RKISPP](DUAL_ISPP.md).
По умолчанию сохраняется однокамерный режим mainpath.

Камерный тракт: `mtv3_cam_daemon` (MP без rkaiq/ISPP, свои AE/AWB/CCM) публикует
NV12-кадры в `/dev/shm/mtv3cam`; приложение — C++ SeeSharp
(`sw/cpp/SeeSharp`, перенесён из legacy), собранный с `-DMTV3_BOARD=ON`:
источник кадров `ShmSource` вместо `cv::VideoCapture`, headless-сток вместо
imshow/VideoWriter.

Python-ветка (SeeSharpPy + py36ify) отменена: python3 для target в buildroot
2018.02 собирается с конфликтами. Файлы (`py36ify.py`,
`SeeSharpPy/.../shm_source.py`) оставлены на случай возврата.

## Состав board/mtv3-rv1126

| Файл | Назначение |
|---|---|
| `mtv3_cam_daemon.c` | демон камеры; `--shm` (ринг NV12, 3 слота, seq); wbGain автоселекта CCM заполнены |
| `init_mp.sh` | поднятие media-графа (мост OFF, mainpath ON) — до демона |
| `S60mtv3` | автостарт: init → демон (respawn) → mainCV (respawn) |
| `Makefile` | кросс-сборка демона (вне conda!) |
| `toolchain-rv1126.cmake` | CMake-тулчейн для сборки SeeSharp под RV1126 |
| `opencv3-aruco.mk.add` | подключение contrib/aruco к opencv3 3.3.0 (инструкция в шапке) |

Дерево SeeSharp переработано по образцу SeeSharpPy:

* `pipeline/` — `IFrameSource` (интерфейс), `CameraSource` (десктоп),
  `ShmSource` (модуль), `Pipeline` (3 потока, bounded-очереди с дропом,
  sink-колбэк вместо display-потока); `main.cpp` — composition root.
* `processing/classifier_processor` — NN-классификатор кадра:
  десктоп — cv::dnn + ONNX, модуль — NPU через `nn/rknn_classifier`
  (librknn_api). Выбор: `"processing_mode": "classification"` в config.json,
  секция `classification` там же (пути моделей, классы, порог).
* CMake: опция `MTV3_BOARD` (shm-источник, headless, rknn), fallback на
  вендоренный nlohmann_json.
* Общие транспорты: полные метаданные JSON по UDP, облегчённые бинарные
  метаданные по UART и составной USB gadget (CDC ACM + RNDIS). DXL остаётся
  специфичным для CM5; SystemAdmin доступен на обеих платформах.

## Нейросеть-классификатор (sw/common/nn/)

Контракт препроцессинга везде одинаков: RGB, 64x64, x/255.
Артефакты — в `sw/common/models/`.

1. `simple_classifier.py train --data <data_dir> --out models --export` —
   обучение (папка на класс) и экспорт `models/simple_classifier.onnx`
   (opset 10). Требует PyTorch на хосте.
2. Десктоп-проверка: положить onnx рядом с mainCV, режим classification.
3. `onnx2rknn.py simple_classifier.onnx dataset.txt` — в окружении
   rknn-toolkit 1.6.1 (conda rknn, AVX); dataset.txt — 50-200 jpg с камеры
   (из nv12-дампов, команды в шапке скрипта). → `simple_classifier.rknn`.
4. На модуль: `/opt/seesharp/simple_classifier.rknn` (+ config.json с
   классами). NPU должен быть жив (galcore, частота ограничена 600 МГц).

## YOLO на RKNN

Режим `object_detection` использует `RknnYoloProcessor` и не требует OpenCV
DNN на модуле. Поддерживается одна выходная тензорная матрица с уже
декодированными координатами `cx, cy, w, h`:

* YOLOv8/11: `[1, 4 + classes, predictions]`, `output_layout` =
  `channels_first`, `output_has_objectness` = `false`;
* YOLOv5: `[1, predictions, 5 + classes]`, `output_layout` =
  `predictions_first`, `output_has_objectness` = `true`.

Сегментация (YOLOv8/11-seg): два выхода — `[1, 4 + classes + 32, predictions]`
и прототипы масок `[1, 32, H/4, W/4]`; в конфигурации
`object_detection.mask_coefficients` = 32 и `output_attributes` =
`4 + classes + 32`. Порядок выходов не важен: прототипы опознаются по числу
элементов. Контур маски передаётся в поле `contour` JSON-метаданных.

Конвертация выполняется в окружении RKNN Toolkit 1.6.1:

```sh
cd common/config/nn
python onnx2rknn_yolo.py /path/to/yolo11n.onnx dataset.txt --size 640
```

Готовую ONNX-модель и COCO labels можно скачать, а затем преобразовать командами:

```sh
cd board/mtv3-rv1126
make yolo-download
make yolo-rknn DATASET=/absolute/path/to/dataset.txt \
  RKNN_PYTHON=/path/to/rknn-toolkit/bin/python
```

Результаты сохраняются в `common/models/yolo11n.onnx`, `common/models/coco.names`
и `common/models/yolo11n.rknn`. Конвертер находится в
`common/config/nn/onnx2rknn_yolo.py` и должен запускаться на x86_64-хосте в
окружении RKNN Toolkit 1.6.1, а не на RV1126.
Проверка через x86-симулятор по умолчанию отключена, поскольку старые сборки
RKNN Toolkit могут завершаться с `Illegal instruction` на CPU без нужного набора
инструкций. Для явной проверки можно добавить конвертеру `--check-runtime`.

В `dataset.txt` должно быть 50–200 репрезентативных изображений с камеры.
После конвертации проверить напечатанную форму выхода. Для COCO и YOLO11
ожидается один выход на 84 атрибута; для YOLOv5 COCO — 85 атрибутов.

На устройство установить:

```sh
install -m 0755 mainCV /opt/seesharp/mainCV
install -m 0644 yolo11n.rknn /opt/seesharp/yolo11n.rknn
install -m 0644 coco.names /opt/seesharp/coco.names
install -m 0644 config.json /opt/seesharp/config.json
```

В конфиге MTV3 заданы `model_rknn`, `output_layout`, `output_attributes` и
`output_has_objectness`. Если Toolkit 1.6.1 не принимает конкретный экспорт
YOLO11, следует использовать совместимый одно-выходный ONNX либо YOLOv5 и
изменить три параметра выхода согласно форме модели.

## SSD Inception V2 на MTV3

В контейнере SDK из корня репозитория выполните

```sh
make -C board/mtv3-rv1126 ssd-assets
mtv3-cmake
cmake --build cpp/SeeSharp/build-rv1126 --target mtv3_ssd_smoke
```

Для установки на модуль с обновлённым `mainCV` выполните с хоста

```sh
adb push common/models/ssd /opt/seesharp/
```

Используйте три файла из `external/rknpu/rknn/rknn_api/examples/rknn_ssd_demo/model`.
У одноимённой модели из rkmedia другое содержимое. В веб-интерфейсе выберите
детекцию объектов и нажмите «Применить SSD Inception V2». «Сохранить» сохраняет
выбор после перезапуска, «Вернуть стандартную модель» возвращает YOLO11n.

Фабрика выбирает SSD по имени файла `ssd_inception_v2_rv1109_rv1126.rknn` в
`object_detection.model_rknn`. Файл `box_priors.txt` лежит рядом с моделью,
`class_names_file` указывает на `coco_labels_list.txt` из SDK. Фон и пустые
категории пропускаются, ID в метаданных соответствуют 80 классам COCO с нуля.
Работают `confidence_threshold`, `nms_threshold`, `max_objects` и `class_colors`.
SSD использует фиксированный вход BGR 300×300 и два выходных тензора.
Параметры компоновки выхода YOLO для него не используются.

При захвате RGA переводит NV12 в BGR, затем SSD растягивает кадр до 300×300
через RGA. В случае ошибки OpenCV выполняет соответствующую операцию.
Проверка на модуле с файлом `road.bmp` из того же примера SDK

```sh
cd /opt/seesharp/ssd
/tmp/mtv3_ssd_smoke ssd_inception_v2_rv1109_rv1126.rknn coco_labels_list.txt /tmp/road.bmp
grep RGA /tmp/mtv3.app.log
```

Перед проверкой скопируйте `mtv3_ssd_smoke` и `road.bmp` в `/tmp` и установите
право на запуск теста. Тест сравнивает цвета с OpenCV и проверяет обнаружение
человека, велосипеда и автомобиля.

## Порядок действий

### Среда разработки в Docker (`docker/`)

Rockchip SDK `rv1126_rv1109_linux_ai_camera_release_20210306` (buildroot 2018.02,
kernel 4.19, u-boot 2017.09) собирается только на старом хосте: host-пакеты
buildroot 2018.02 не собираются на glibc >= 2.28, dtc ядра/u-boot ломается на
gcc >= 10, а wheels RKNN Toolkit 1.6.1 требуют python 3.6. Поэтому образ
`docker/Dockerfile` основан на **Ubuntu 18.04** и содержит всё, что нужно
независимо от host-системы (Linux, Windows + WSL2, macOS; на arm64-хостах
работает через эмуляцию `linux/amd64`, медленно):

| Что | Чем |
|---|---|
| `./build.sh uboot / kernel / rootfs / all / updateimg` | gcc 7.5, python 2.7/3.6, bison/flex/texinfo, fakeroot, genext2fs, i386-библиотеки для rkbin |
| кросс-сборка SeeSharp и демона | CMake 3.27 (Kitware), ninja, ccache, тулчейн buildroot из SDK в `PATH` |
| прошивка | Linux: `rkdeveloptool` в образе, `upgrade_tool` из SDK; `MTV3_USB=1`. Windows: `mtv3-export-img` и `RKDevTool` на хосте |
| onnx -> rknn | стадия `--rknn`: RKNN Toolkit 1.6.1 (python 3.6, x86_64) |

Файлы: `Dockerfile`, `build-image.sh` (сборка образа), `init-sdk.sh`
(получение SDK из GitLab `firefly-linux` через `repo`), `import-sdk.sh`
(распаковка SDK-архива в docker volume), `run-sdk.sh` (shell/команда в контейнере),
`mtv3-bsp.sh` (overlay/patches платы из репозитория `mtv3-bsp`), `entrypoint.sh`,
`bashrc.sdk` (функции `sdk`, `sdk-kernel`, `sdk-rootfs`, `sdk-brconfig`,
`mtv3-cmake`, `mtv3-daemon`). Справочник по SDK и устройству `mtv3-bsp` — в
`docs/MTV3_SDK_BUILD_RU.md`; пошаговый полный цикл от клонирования SDK до прошивки,
ADB и веб-интерфейса — в `docs/MTV3_FROM_SCRATCH_RU.md`.

SDK в образ **не входит**. Он живёт либо в docker volume `mtv3-rv1126-sdk`
(по умолчанию; на Docker Desktop это единственный быстрый вариант), либо в
каталоге хоста (`RV1126_SDK=/abs/path`). Домашний каталог контейнера — volume
`mtv3-rv1126-home` (ccache, история, конфиг git). Место: ~25 ГБ после распаковки,
~60 ГБ после полной сборки — в docker data-root, а не в `$HOME`.

```sh
cd mtv3-vision
sh board/mtv3-rv1126/docker/build-image.sh            # образ mtv3-rv1126-sdk:latest
sh board/mtv3-rv1126/docker/init-sdk.sh               # SDK v2.3.3b из GitLab (repo init/sync), или:
sh board/mtv3-rv1126/docker/import-sdk.sh \
   /path/to/rv1126_rv1109_linux_ai_camera_release_20210306.tgz   # из tar-архива, md5 рядом — проверится
sh board/mtv3-rv1126/docker/run-sdk.sh                # интерактивный shell
```

Внутри контейнера SDK доступен как `/proj/rv1126_sdk_ai`, репозиторий — как
`/work/mtv3-vision`; результаты остаются в volume/каталогах после выхода:

```sh
sdk lunch                      # один раз: выбрать defconfig *mtv3*
sdk uboot && sdk kernel        # пересборка загрузчика и ядра
sdk rootfs                     # buildroot: rootfs + тулчейн + staging (OpenCV)
sdk firmware && sdk updateimg  # rockdev/ -> update.img
sdk-brconfig                   # menuconfig buildroot для defconfig mtv3

mtv3-cmake                     # SeeSharp -> cpp/SeeSharp/build-rv1126/mainCV
mtv3-daemon                    # board/mtv3-rv1126/mtv3_cam_daemon
```

Одна команда без интерактивного shell и прошивка по USB (Linux-хост):

```sh
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc 'sdk rootfs'
MTV3_USB=1 sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc \
   'rkdeveloptool ld && cd $RV1126_SDK && ./rkflash.sh'   # или upgrade_tool uf rockdev/update.img
```

На Windows-хосте проброс Rockusb-устройства в WSL2 через `usbipd` ненадёжен, поэтому
образ копируется на хост и записывается `RKDevTool` (подробно — в
`docs/MTV3_SDK_BUILD_RU.md`, раздел 7.2):

```sh
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc mtv3-export-img   # rockdev/ -> firmware/
```

Полный цикл одной командой (изменения платы, U-Boot, ядро, rootfs, SeeSharp, демон,
`rockdev/update.img`); `mtv3-bsp` или `mtv3-bsp-clean`, лежащий рядом с `mtv3-vision`,
монтируется сам, другой путь задаётся `MTV3_BSP`:

```sh
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc mtv3-build-all
```

Конвертация моделей внутри той же среды. Образ с RKNN Toolkit (тег `rknn`, на ~3 ГБ
больше) включает всё из `latest`; если он собран, `run-sdk.sh` берёт его сам:

```sh
sh board/mtv3-rv1126/docker/build-image.sh --rknn
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc \
   'mtv3-rknn-yolo common/models/yolo11n.onnx dataset.txt --size 640'
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc \
   'mtv3-rknn-cls common/models/simple_classifier.onnx dataset.txt'
```

Процессор хоста должен поддерживать AVX (требование TensorFlow внутри тулкита).

Стандартные модели для rootfs (YOLO11n на COCO и классификатор SqueezeNet 1.1 на
ImageNet) собираются одной целью; результат ложится в `common/models/`, откуда
post-build-скрипт копирует `*.rknn` и `*.names` в `/opt/seesharp`:

```sh
sh board/mtv3-rv1126/docker/run-sdk.sh bash -lc    'make -C board/mtv3-rv1126 models-rknn [DATASET=/work/mtv3-vision/dataset.txt]'
```

Для YOLO нужен `common/models/yolo11n_opset11.onnx`: RKNN Toolkit 1.x читает ONNX с
opset не выше 11, а файл из `make yolo-download` (opset 19) подходит только OpenCV DNN.
Экспорт на хосте с Ultralytics:
`yolo export model=yolo11n.pt format=onnx opset=11 imgsz=640 simplify=True`.
Без `DATASET` модели не квантуются (fp16) и работают на NPU заметно медленнее.

Windows: нужен Docker Desktop с WSL-бэкендом, команды выполняются из WSL2 или Git Bash.
Репозитории могут лежать на диске Windows: `.gitattributes` держит скрипты с LF, а
`mtv3-bsp apply` сам убирает CRLF у файлов `mtv3-bsp` во временной копии. SDK держите в
docker volume (по умолчанию), а не в каталоге Windows: сборка на `/mnt/c` идёт в разы
медленнее, и buildroot нужны права и регистр имён файловой системы Linux.

1. **Rootfs (defconfig, сборка вне conda).** Python-строки, если добавлялись,
   убрать (`BR2_PACKAGE_PYTHON3`, `BR2_PACKAGE_PYTHON_NUMPY`,
   `BR2_PACKAGE_OPENCV3_LIB_PYTHON`). Оставить/добавить:
   ```
   BR2_PACKAGE_OPENCV3=y
   BR2_PACKAGE_OPENCV3_LIB_CALIB3D=y
   BR2_PACKAGE_OPENCV3_LIB_IMGCODECS=y
   BR2_PACKAGE_OPENCV3_WITH_JPEG=y
   BR2_PACKAGE_OPENCV3_WITH_PNG=y
   BR2_PACKAGE_IPROUTE2=y
   BR2_PACKAGE_WPA_SUPPLICANT=y
   BR2_PACKAGE_WPA_SUPPLICANT_PASSPHRASE=y
   BR2_PACKAGE_HOSTAPD=y
   ```
   (calib3d нужен aruco и тянет imgproc/features2d; highgui/videoio не нужны.)
   Aruco: применить `opencv3-aruco.mk.add`. Затем `./build.sh rootfs` и
   обязательный readback: `grep OPENCV3 buildroot/output/rockchip_*/.config`.

2. **Приложение** (хост):
   ```
   cd sw/cpp/SeeSharp
   mkdir -p third_party/nlohmann
   wget -O third_party/nlohmann/json.hpp \
     https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp
   mkdir build-rv1126 && cd build-rv1126
   cmake -DCMAKE_TOOLCHAIN_FILE=../../../board/mtv3-rv1126/toolchain-rv1126.cmake \
         -DMTV3_BOARD=ON ..
   make -j$(nproc)
   ```
   Требование: rootfs из п.1 уже собран (OpenCVConfig.cmake живёт в staging).
   Для `MTV3_BOARD` начальный конфиг берётся из
   `common/config/config/config.json`. Другой профиль можно передать явно:
   ```
   cmake -DSEESHARP_CONFIG_FILE=/absolute/path/to/config.json ...
   ```

3. **Демон:** `make` в board/mtv3-rv1126 → `mtv3_cam_daemon`.

4. **Ручной прогон на борту:**
   ```
   ./init_mp.sh 2112 1568
   ./mtv3_cam_daemon --shm --ccm auto -s 108 --hz 50 -w 1056 -h 784 &
   cd /opt/seesharp && ./mainCV        # печатает fps каждые 100 кадров
   ```
   CV-разрешение задаёт `-w/-h` демона (скейлит resizer mainpath; сенсор
   остаётся в 2112x1568).

5. **Прошивка:** overlay rootfs:
   `/usr/bin/{mtv3_cam_daemon,init_mp.sh,mtv3_network.sh,mtv3_usb_gadget.sh}`,
   `/opt/seesharp/{mainCV,config.json}`, `/etc/init.d/S60mtv3` (chmod +x).
   Автостарты ispserver/aiserver/uvc_app убрать из defconfig (S60mtv3 их
   дополнительно убивает).

6. **Проверка:** полная перепрошивка → автостарт → `/tmp/mtv3.*.log`, fps из
   лога mainCV; отсюда финальное CV-разрешение.

## Передача метаданных

В профиле MTV3 оба транспорта изначально выключены. Это предотвращает захват
UART консоли и отправку UDP на неподтверждённый адрес при первом запуске.

UDP JSON включается в секции `transports.udp_metadata`:

```json
{
  "enabled": true,
  "format": "json",
  "host": "192.168.1.2",
  "port": 5000
}
```

Для UART сначала определить свободный порт на целевой прошивке:

```sh
cat /proc/cmdline
ls -l /dev/ttyS* /dev/ttyFIQ* 2>/dev/null
dmesg | grep -Ei 'tty|uart|serial'
```

Нельзя использовать устройство, указанное в `console=`. После проверки задать
реальный порт в `transports.uart_binary.device` и установить `enabled: true`.
Формат кадра описан в `board/raspberry-cm5/TRANSPORTS.md` в разделе
`UART lightweight binary protocol`; реализация одинакова для CM5 и RV1126.

Настройки транспортов читаются при запуске. После изменения через веб-интерфейс
конфигурацию нужно сохранить и перезапустить `mainCV` или `S60mtv3`.

## USB CDC ACM и RNDIS

`mtv3_usb_gadget.sh` создаёт составное USB-устройство: `/dev/ttyGS0` передаёт
метаданные и JPEG-кадры протокола `usb_stream`, а сетевой интерфейс RNDIS (`usb0`, на
ядре Rockchip 4.19 — `eth0`; имя скрипт читает из configfs) предоставляет веб-интерфейс
по адресу `http://192.168.7.2:8081`. Компьютер получает адрес `192.168.7.1` по DHCP от
`dnsmasq` на модуле. RNDIS идёт первым интерфейсом с классом `E0/01/03` и MS OS
descriptor `RNDIS`: иначе Windows не ставит или не запускает штатный драйвер. Профиль MTV3 включает USB-поток с ограничением
640 пикселей и 5 FPS, чтобы не перегружать CPU.

Для ядра требуются `CONFIG_USB_GADGET`, `CONFIG_USB_CONFIGFS`,
`CONFIG_USB_CONFIGFS_ACM`, `CONFIG_USB_CONFIGFS_RNDIS` и gadget-режим USB-контроллера.
В rootfs также нужны configfs, `libcomposite` и `ip` из iproute2. Скрипт отвязывает
штатный UVC gadget от UDC: одновременно использовать штатный UVC и этот составной
gadget на одном контроллере нельзя.

Проверка на модуле:

```sh
/usr/bin/mtv3_usb_gadget.sh status
ls -l /dev/ttyGS0
tail -f /tmp/mtv3.usb.log
```

Формат записей и платформонезависимый тестовый receiver описаны в
`board/raspberry-cm5/TRANSPORTS.md` и `board/raspberry-cm5/usb_stream_receiver.py`.

## Системное администрирование в Buildroot

HTTP API системного статуса, процессов, файлов и терминала доступен и на MTV3.
Статус интерфейсов читается через `getifaddrs`, а процессы — непосредственно из
`/proc`, поэтому GNU `ps`, `nmcli` и systemd не требуются.

Для доступа задать непустой `system_admin.token` в целевом `config.json`.
Терминал по умолчанию выключен и включается отдельным параметром
`terminal_enabled`. Файловый API ограничен каталогом `file_root`.

Изменение сети выполняет `/usr/bin/mtv3_network.sh`. Поддерживаются:

* `dhcp` — адрес через BusyBox `udhcpc`;
* `static` — статический адрес, шлюз и DNS;
* `client` — `wpa_supplicant` и DHCP;
* `ap` — `hostapd`, адрес `192.168.4.1/24` и `udhcpd`, если он установлен.

Скрипт должен принадлежать root и не быть доступен для записи пользователю
веб-приложения:

```sh
install -o root -g root -m 0755 mtv3_network.sh /usr/bin/mtv3_network.sh
```

## Изменения на MTV3 от 14 декабря 2026 года

* **Запуск и индикация.** `S60mtv3` гасит светодиоды при запуске. Пока работает
  `mainCV`, зелёный светодиод мигает раз в 4 секунды (200 мс светится, 3800 мс
  погашен). Для старого дерева устройств, где драйвер назначен на GPIO96,
  скрипт управляет физическим светодиодом через GPIO97.
* **Изображение.** В «Общих параметрах» доступны яркость, контраст, коррекция
  экспозиции, баланс белого и цветовые профили. Для нейтрального изображения
  задайте `brightness=0`, `contrast=1`, `exposure_ev=0`,
  `white_balance_bgr=[1,1,1]`, `color_preset=natural`. Другие профили —
  `warm`, `cool`, `grayscale`, `sepia`, `negative`. Коррекция программная.
* **Захват и детекция.** При отключённой обработке измерено около 30 кадров/с
  по счётчику кадров в общей памяти при 1056×784. Веб-просмотр ограничен
  отдельно. Для [SSD Inception V2](#ssd-inception-v2-на-mtv3) из SDK добавлены
  преобразование NV12 → BGR и масштабирование через RGA. Скорость захвата
  не характеризует скорость детекции.
* **Фокус.** Добавлены ручное управление, автофокус по выбранной точке
  и включение обоих приводов при старте. Результаты проверки приведены ниже.

## Фокус OV13850 с приводом DW9714P

В «Общих параметрах» откройте «Фокус объектива». Перемещение ползунка
включает ручной режим. Значение 0–800 задаёт код привода, а не расстояние.
Выберите «Автофокус» или нажмите на точку исходного видео. Кнопка
«Фокус по центру» возвращает область в центр. В режиме blobs перетаскивание
по-прежнему рисует контур. При редактировании связей и в режиме JSON
нажатия для фокусировки отключены.

Настройки действуют сразу. Кнопка «Сохранить» записывает их в
`general_params.focus`. Пример для автофокуса по центру

```json
{"mode":"auto","camera":1,"position":0,"x":0.5,"y":0.5}
```

Для старого конфига без `focus` действует ручной режим с положением 0.
Если поле `camera` отсутствует, используется камера 0. Выбор камеры 1
в разделе фокусировки запускает автофокус по её центру. В режиме «1»
или «Обе» можно нажать на нужную деталь исходного видео камеры 1.
Оба привода получают одну команду, резкость оценивается по выбранной камере.
Камера 1 читается из `/dev/shm/mtv3cam1` даже без зрителей MJPEG.
Поворот её превью на 180° учитывается при выборе области резкости.
Если поток 1 пропал, автофокус ждёт его восстановления. Для фиксации
фокуса перед стереокалибровкой перейдите в ручной режим.
Координаты нормированы от 0 до 1 относительно показанного исходного кадра,
начало в левом верхнем углу. При повороте камеры координаты пересчитываются.
Автофокус измеряет резкость по яркостному каналу NV12 до цветокоррекции,
сначала грубо, затем с меньшим шагом. При недостаточном контрасте привод
возвращается в исходное положение. При устойчивом падении резкости поиск
повторяется. Чтобы удерживать найденную позицию, выберите «Ручной».

`GET /focus` возвращает настройки, состояние и код положения. `POST /focus`
принимает объект из примера выше с режимом `manual` или `auto`. Для чтения
и записи используется `/dev/i2c-1` по семибитному адресу `0x0c`. Вывод
положения отражает код драйвера, а не механическое измерение. Если привод
недоступен, видео продолжает работать. После устранения ошибки повторите
команду фокусировки.

### Включение обоих приводов и проверка после загрузки

На YDS-OV13850-L55B V2.2 контакт 5 питает привод (2,8 В), контакт 6
управляет его отключением (`PWDN_VCM`, низкий уровень отключает привод).
На MTV3 после `init_mp.sh` и до запуска демона функция `enable_vcm` в
`/etc/init.d/S60mtv3` выставляет высокий уровень на обеих линиях и ждёт 10 мс.
При повторном запуске скрипт не сбрасывает линии в ноль.

| Разъём | Линия | Что показала проверка на модуле |
|---|---|---|
| J5 | GPIO1_D6, GPIO62 | При низком уровне резкость активного видеопотока не менялась во всём диапазоне 0–800. |
| J6 | GPIO1_D7, GPIO63 | Переход в высокий уровень сбрасывал код, читаемый по I²C. Одной этой линии для фокусировки активной камеры было недостаточно. |

Обе линии разрешения включены одновременно. `mainCV` отправляет одну
команду на `/dev/i2c-1` по адресу `0x0c`. Задать разные положения
двум объективам через этот общий адрес нельзя.

При обновлении действующего модуля перенесите изменения `S60mtv3` вместе
с приложением. Сравните `DAEMON_ARGS` перед заменой скрипта. На проверенном
модуле сохранён дополнительный аргумент `-b 64`. Обновление одного
`mainCV` не включает GPIO62 при загрузке.

После загрузки откройте `adb shell` и выполните проверку на модуле.

```sh
pidof mtv3_cam_daemon mainCV
for n in 62 63; do
    echo "GPIO$n"
    cat /sys/class/gpio/gpio$n/direction /sys/class/gpio/gpio$n/value
done
grep 'Lens enable failed' /tmp/mtv3.init.log
wget -qO- http://127.0.0.1:8081/focus
```

Для каждой линии ожидаются `out` и `1`. При успешном включении `grep`
ничего не выводит. Если код меняется, а изображение остаётся одинаковым,
проверьте обе линии и сравните резкость одной и той же надписи на кадрах
при разных положениях. Состояние `low_contrast` возможно и при отключённом
приводе. В ходе проверки запускали функцию включения с обеими отключёнными
линиями и повторно с уже включёнными. Полная перезагрузка с этой версией
скрипта пока не проверена.

### Контрольный опыт на расстоянии около 15 см

В кадре 1056×784 использовали надпись «WE GET LOVE» и логотип над ней.
Для участка `x=430…639`, `y=390…549` канала Y после гауссова размытия
5×5 (σ = 1) вычисляли среднее значение `SobelX² + SobelY²`. Чем выше
число, тем резче границы в данном участке при одинаковом освещении.

| Включённые линии | Код 0 | Код 352 | Код 800 | Возврат к 0 |
|---|---:|---:|---:|---:|
| Только GPIO63 | 624 | 628 | 628 | 627 |
| Только GPIO62 | 627 | 1045 | 58 | 632 |
| Обе | 637 | 1049 | 58 | 644 |

При выборе надписи (`x=0.505`, `y=0.65`) автофокус дважды перешёл
в `locked` с кодами 352 и 336. Эти значения относятся к конкретной сцене.
Для другой дистанции выберите точку на объекте заново.

## Веб-видеопоток

MJPEG-кодирование выполняется одним общим worker-потоком. Исходное и
аннотированное изображения кодируются один раз, после чего все подключённые
браузеры читают один JPEG-кэш. Медленный клиент не запускает дополнительное
кодирование и не блокирует pipeline обработки.

Профиль MTV3 использует безопасные для CPU значения:

```json
"web_preview": {
  "enabled": true,
  "jpeg_quality": 65,
  "max_fps": 8,
  "max_width": 640
}
```

`max_width` уменьшает изображение только для веб-просмотра и не влияет на
разрешение детектора или координаты метаданных. Изменения параметров применяются
без перезапуска. При высокой загрузке сначала уменьшать `max_fps` до 5, затем
`max_width` до 480 и `jpeg_quality` до 55.

## Протокол shm (v1)

`/dev/shm/mtv3cam`: заголовок 64 Б little-endian
`u32 magic("M3SH"=0x4D335348), version, w, h, stride, fmt(0=NV12), nslot(3),
slot_size, seq, ts_ms, reserved[6]`, далее слоты подряд.
`seq` — число завершённых кадров, последний кадр в слоте `(seq-1) % nslot`;
писатель инкрементирует seq после memcpy (с барьером), читатель перечитывает
seq после копии — расхождение ≥ nslot-1 означает порванный кадр (ретрай).
Реализации: демон (писатель), `SeeSharp .../pipeline/shm_source.{hpp,cpp}` (C++),
`SeeSharpPy .../pipeline/shm_source.py` (python, для отладки на хосте).
