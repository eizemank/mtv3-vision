/*
 * mtv3_cam_daemon.c — rkisp mainpath или --ispp 0/1 (scale0), без rkaiq.
 *   захват NV12 (MPLANE MMAP) + AE (гистограмма Y -> exposure/gain сенсора)
 *   + AWB gray-world (выходные U/V -> AWB_GAIN через rkisp-input-params)
 *   + BLS/GAMMA_OUT при старте.
 *
 * BLS (-b) — уровень чёрного в 12-битной шкале ISP. У OV13850 он равен 16 в
 * 10 битах, то есть 64. Завышенное значение (было 256) в тёмной сцене обнуляет
 * красный и синий каналы: кадр тёмный и зелёный, AWB упирается в предел.
 *
 * Объединяет и заменяет mtv3_mp_ae.c и mtv3_isp_params.c (те остаются как
 * отладочные утилиты). Граф должен быть поднят init_mp.sh.
 *
 * Сборка: $CC -O2 -Wall -o mtv3_cam_daemon mtv3_cam_daemon.c -lm
 * Запуск: mtv3_cam_daemon [-w 2112] [-h 1568] [-t 110] [-f 30] [--hz 50]
 *                         [-b 64] [--awb 1] [-n 0] [-o /tmp/dump.nv12] [--shm]
 *
 * --shm: публикация кадров в /dev/shm/mtv3cam (ринг NV12 на 3 слота) для
 * приложения (SeeSharpPy ShmSource). Для CV задавайте уменьшенный -w/-h
 * (напр. 1056x784). --ispp 1 публикует отдельное кольцо /dev/shm/mtv3cam1.
 *
 * Контуры:
 *   AE  — каждый кадр замер, коррекция раз в SETTLE кадров (латентность сенсора);
 *   AWB — раз в AWB_PERIOD кадров, цель mean(U)=mean(V)=128 по зонам с валидным Y.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <semaphore.h>
#include "camera_controls.h"
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <linux/v4l2-subdev.h>

/* rkisp2-config.h написан в kernel-стиле: шим типов для юзерспейса */
#include <linux/types.h>
typedef __u8  u8;  typedef __u16 u16; typedef __u32 u32; typedef __u64 u64;
typedef __s8  s8;  typedef __s16 s16; typedef __s32 s32; typedef __s64 s64;
#ifndef BIT
#define BIT(x)     (1UL << (x))
#endif
#ifndef BIT_ULL
#define BIT_ULL(x) (1ULL << (x))
#endif
#include <linux/rkisp2-config.h>

/* старые sysroot-заголовки пребилт-тулчейна не знают META_OUTPUT (ядро 4.19+ его имеет) */
#ifndef V4L2_BUF_TYPE_META_OUTPUT
#define V4L2_BUF_TYPE_META_OUTPUT 14
#endif

#define NBUF 4
#define SETTLE 3
#define AWB_PERIOD 15
#define GAIN_MIN 16
#define GAIN_MAX 248
#define EXP_MIN 4
#define AWB_MIN 128            /* 0.5x */
#define AWB_MAX 1023 /* CIF_ISP_AWB_GAIN_R_SET masks to 10 bits */
#define AWB_G_MIN 180          /* нижний предел зелёного (fallback на тёплом свете) */

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
	return r;
}

/* Each virtual device repeats the same video node names. Scope by parent. */
static int ispp = -1;

static int find_node(const char *substr, const char *prefix, char *out, size_t olen)
{
	char root[128] = "/sys/class/video4linux";
	if (!strcmp(substr, "stream_cif_mipi_id0"))
		strcpy(root, "/sys/bus/platform/devices/rkcif_mipi_lvds/video4linux");
	else if (!strcmp(prefix, "video") || !strcmp(substr, "rkisp-isp-subdev"))
		snprintf(root, sizeof(root), "/sys/bus/platform/devices/%s-vir%d/video4linux",
			 !strcmp(substr, "rkispp_scale0") ? "rkispp" : "rkisp",
			 ispp == 1 ? 1 : 0);
	DIR *d = opendir(root);
	struct dirent *e;
	char path[512], name[128];

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		FILE *f;
		if (strncmp(e->d_name, prefix, strlen(prefix)) ||
		    strlen(e->d_name) + sizeof("/dev/") > olen)
			continue;
		snprintf(path, sizeof(path), "%s/%s/name", root, e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) && strstr(name, substr)) {
			fclose(f);
			memcpy(out, "/dev/", 5);
			memcpy(out + 5, e->d_name, strlen(e->d_name) + 1);
			closedir(d);
			return 0;
		}
		fclose(f);
	}
	closedir(d);
	return -1;
}

/* RV1126 shares one ISP between virtual cameras. Feed the short exposure
 * raw reader with exported capture buffers, returning each one to the
 * sensor only after RAW_RD has finished. The ISP parameter queue can
 * block awaiting a frame, so keep this loop independent of AE/AWB. */
struct params_ctx;
static int params_submit_pending(struct params_ctx *p, uint32_t sequence);

struct readback {
	struct params_ctx *params;
	int tx, rx, isp, dma[NBUF];
	unsigned int bytes;
};

static int raw_open(const char *name, const char *prefix)
{
	char path[64];
	if (find_node(name, prefix, path, sizeof(path))) {
		fprintf(stderr, "Missing %s\n", name);
		return -1;
	}
	printf("%s=%s\n", name, path);
	return open(path, O_RDWR | O_CLOEXEC);
}

static int raw_init(struct readback *r, unsigned int w, unsigned int h)
{
	r->tx = raw_open(ispp ? "stream_cif_mipi_id0" : "rkisp_rawwr2", "video");
	r->rx = raw_open("rkisp_rawrd2_s", "video");
	r->isp = raw_open("rkisp-isp-subdev", "v4l-subdev");
	if (r->tx < 0 || r->rx < 0 || r->isp < 0)
		return -1;
	unsigned int stride = 0;
	for (int out = 0; out < 2; out++) {
		int fd = out ? r->rx : r->tx;
		struct v4l2_format f = { .type = out ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE :
							V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
		struct v4l2_pix_format_mplane *p = &f.fmt.pix_mp;
		p->width = w;
		p->height = h;
		p->pixelformat = V4L2_PIX_FMT_SBGGR10;
		p->field = V4L2_FIELD_NONE;
		p->num_planes = 1;
		if (xioctl(fd, VIDIOC_S_FMT, &f) < 0)
			return -1;
		printf("raw %s %ux%u stride=%u size=%u\n", out ? "in" : "out",
		       p->width, p->height, p->plane_fmt[0].bytesperline, p->plane_fmt[0].sizeimage);
		if (p->width != w || p->height != h || p->num_planes != 1 ||
		    p->pixelformat != V4L2_PIX_FMT_SBGGR10 ||
		    (out && stride != p->plane_fmt[0].bytesperline)) {
			errno = EINVAL;
			return -1;
		}
		stride = p->plane_fmt[0].bytesperline;
		r->bytes = p->plane_fmt[0].sizeimage;
		struct v4l2_requestbuffers req = { .count = NBUF, .type = f.type,
			.memory = out ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP };
		if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0 || req.count < NBUF)
			return -1;
	}
	for (unsigned int i = 0; i < NBUF; i++) {
		struct v4l2_exportbuffer e = { .index = i, .flags = O_CLOEXEC,
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
		struct v4l2_plane pl = {0};
		struct v4l2_buffer b = { .index = i, .type = e.type, .length = 1,
			.memory = V4L2_MEMORY_MMAP, .m.planes = &pl };
		if (xioctl(r->tx, VIDIOC_QUERYBUF, &b) < 0 || pl.length < r->bytes ||
		    xioctl(r->tx, VIDIOC_EXPBUF, &e) < 0)
			return -1;
		r->dma[i] = e.fd;
		if (xioctl(r->tx, VIDIOC_QBUF, &b) < 0)
			return -1;
	}
	return 0;
}

/* Bound stalls so the supervisor can recover, and give finite captures
 * a cancellation point even when the sensor stops sending frames. */
static int raw_wait(int fd, short events)
{
	struct pollfd p = { .fd = fd, .events = events };
	int ret;
	do {
		ret = poll(&p, 1, 3000);
	} while (ret < 0 && errno == EINTR);
	if (ret > 0 && (p.revents & events))
		return 0;
	if (ret >= 0)
		errno = ret ? EIO : ETIMEDOUT;
	return -1;
}

static void *raw_feed(void *ctx)
{
	struct readback *r = ctx;
	int tx = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, rx = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	const char *step = "raw STREAMON";
	if (xioctl(r->rx, VIDIOC_STREAMON, &rx) < 0 ||
	    xioctl(r->tx, VIDIOC_STREAMON, &tx) < 0)
		goto failed;
	for (int first = 1;; first = 0) {
		struct v4l2_plane a = {0}, b = {0};
		struct v4l2_buffer src = { .type = tx, .memory = V4L2_MEMORY_MMAP,
			.length = 1, .m.planes = &a };
		struct v4l2_buffer dst = { .type = rx, .memory = V4L2_MEMORY_DMABUF,
			.length = 1, .m.planes = &b };
		step = "raw capture";
		if (raw_wait(r->tx, POLLIN) || xioctl(r->tx, VIDIOC_DQBUF, &src) < 0 ||
		    src.index >= NBUF)
			goto failed;
		dst.index = src.index;
		b.m.fd = r->dma[src.index];
		b.bytesused = r->bytes;
		b.length = a.length;
		step = "raw import";
		if (xioctl(r->rx, VIDIOC_QBUF, &dst) < 0)
			goto failed;
		uint64_t ns = (uint64_t)src.timestamp.tv_sec * 1000000000 + src.timestamp.tv_usec * 1000;
		struct isp2x_csi_trigger trig = { .frame_timestamp = ns, .sof_timestamp = ns,
			.frame_id = src.sequence, .mode = T_START_X1, .times = first };
		step = "raw params";
		if (params_submit_pending(r->params, src.sequence))
			goto failed;
		step = "raw trigger";
		if (xioctl(r->isp, RKISP_CMD_TRIGGER_READ_BACK, &trig) < 0)
			goto failed;
		step = "raw completion";
		if (raw_wait(r->rx, POLLOUT) || xioctl(r->rx, VIDIOC_DQBUF, &dst) < 0 ||
		    dst.index != src.index ||
		    xioctl(r->tx, VIDIOC_QBUF, &src) < 0)
			goto failed;
	}
failed:
	perror(step);
	_exit(1);
}

static int s_ctrl(int fd, uint32_t id, int32_t val)
{
	struct v4l2_control c = { .id = id, .value = val };
	return xioctl(fd, VIDIOC_S_CTRL, &c);
}

static int g_ctrl(int fd, uint32_t id, int32_t *val)
{
	struct v4l2_control c = { .id = id };
	if (xioctl(fd, VIDIOC_G_CTRL, &c) < 0)
		return -1;
	*val = c.value;
	return 0;
}

static int query_range(int fd, uint32_t id, int32_t *mn, int32_t *mx)
{
	struct v4l2_queryctrl q = { .id = id };
	if (xioctl(fd, VIDIOC_QUERYCTRL, &q) < 0)
		return -1;
	*mn = q.minimum;
	*mx = q.maximum;
	return 0;
}

/* ================= ISP params (BLS/GAMMA/AWB_GAIN) ================= */

struct params_ctx {
	double digital;
	int readback, pending;
	sem_t queued;
	int fd;
	void *map;
	size_t maplen;
	struct v4l2_buffer buf;
	int bls;
	uint16_t gr, gg, gb;    /* AWB-гейны, 1x=256 */
	uint8_t sat;            /* CPROC насыщенность, 0x80=1.0x */
	int ccm_en;
	int ccm_update;         /* пометка: слать CCM в cfg_update следующим push */
	int16_t ccm_m[9];       /* CCM, Q7: 1.0 = 128 (полная матрица) */
	int16_t ccm_o[3];       /* офсеты, пиксельный домен */
	int started;
};

/* Readback drops stale frame IDs. Queue only once the next RAW sequence
 * is known, before triggering it. The capture thread owns DQBUF. */
static int params_submit_pending(struct params_ctx *p, uint32_t sequence)
{
	if (!__atomic_exchange_n(&p->pending, 0, __ATOMIC_ACQUIRE))
		return 0;
	((struct isp2x_isp_params_cfg *)p->map)->frame_id = sequence;
	if (xioctl(p->fd, VIDIOC_QBUF, &p->buf) < 0)
		return -1;
	return sem_post(&p->queued);
}

static void params_fill(struct params_ctx *p, int first)
{
	struct isp2x_isp_params_cfg *cfg = p->map;
	int i;

	memset(cfg, 0, sizeof(*cfg));
	cfg->module_ens = ISP2X_MODULE_BLS | ISP2X_MODULE_GOC |
			  ISP2X_MODULE_AWB_GAIN | ISP2X_MODULE_CPROC;
	if (p->ccm_en)
		cfg->module_ens |= ISP2X_MODULE_CCM;
	cfg->module_en_update = first ? cfg->module_ens : 0;
	cfg->module_cfg_update = first ? cfg->module_ens :
		(ISP2X_MODULE_AWB_GAIN | ISP2X_MODULE_GOC |
		 (p->ccm_update ? ISP2X_MODULE_CCM : 0));
	p->ccm_update = 0;
	/* Initial and online-mode buffers use frame zero from memset. */

	cfg->others.bls_cfg.fixed_val.r  = p->bls;
	cfg->others.bls_cfg.fixed_val.gr = p->bls;
	cfg->others.bls_cfg.fixed_val.gb = p->bls;
	cfg->others.bls_cfg.fixed_val.b  = p->bls;

	/* Apply residual low-light gain in the ISP tone curve. Keep black
	 * and white fixed and roll off highlights instead of clipping. */
	double hw = fmin(p->digital, AWB_MAX / fmax(p->gg, fmax(p->gr, p->gb)));
	double lift = p->digital / hw;
	cfg->others.gammaout_cfg.equ_segm = 1;
	cfg->others.gammaout_cfg.offset = 0;
	for (i = 0; i < ISP2X_GAMMA_OUT_MAX_SAMPLES; i++) {
		double x = (double)i / (ISP2X_GAMMA_OUT_MAX_SAMPLES - 1);
		x = lift * x / (1.0 + (lift - 1.0) * x);
		cfg->others.gammaout_cfg.gamma_y[i] =
			(uint16_t)(4095.0 * pow(x, 1.0 / 2.2) + 0.5);
	}

	cfg->others.awb_gain_cfg.gain_red     = (uint16_t)lrint(p->gr * hw);
	cfg->others.awb_gain_cfg.gain_green_r = (uint16_t)lrint(p->gg * hw);
	cfg->others.awb_gain_cfg.gain_green_b = (uint16_t)lrint(p->gg * hw);
	cfg->others.awb_gain_cfg.gain_blue    = (uint16_t)lrint(p->gb * hw);

	/* CPROC: насыщенность/контраст (0x80 = 1.0x), сдвиги нулевые.
	 * VERIFY: семантика *_range (1 = full range); если появится клип/серость —
	 * попробовать 0 (см. isp_params_v2x.c, cproc_config) */
	cfg->others.cproc_cfg.contrast    = 0x80;
	cfg->others.cproc_cfg.sat         = p->sat;
	cfg->others.cproc_cfg.brightness  = 0;
	cfg->others.cproc_cfg.hue         = 0;
	cfg->others.cproc_cfg.y_in_range  = 1;
	cfg->others.cproc_cfg.y_out_range = 1;
	cfg->others.cproc_cfg.c_out_range = 1;

	/* CCM: матрица 3x3 (Q7) + офсеты; альфа-кривая = 1.0 (полное применение). */
	if (p->ccm_en) {
		struct isp2x_ccm_cfg *c = &cfg->others.ccm_cfg;
		/* по rkaiq (Isp20Params.cpp:1302): диагональ пишется как
		 * (coeff-1)*128 — identity железо добавляет само */
		c->coeff0_r = p->ccm_m[0] - 128; c->coeff1_r = p->ccm_m[1];      c->coeff2_r = p->ccm_m[2];
		c->coeff0_g = p->ccm_m[3];       c->coeff1_g = p->ccm_m[4] - 128; c->coeff2_g = p->ccm_m[5];
		c->coeff0_b = p->ccm_m[6];       c->coeff1_b = p->ccm_m[7];      c->coeff2_b = p->ccm_m[8] - 128;
		c->offset_r = p->ccm_o[0]; c->offset_g = p->ccm_o[1]; c->offset_b = p->ccm_o[2];
		/* из донорского IQ (lumaCCM): RGB2Y Q7 (сумма 128), альфа-рампа
		 * 0..1024 — CCM плавно гасится в тенях (меньше цветного шума) */
		c->coeff0_y = 38; c->coeff1_y = 75; c->coeff2_y = 15;
		for (i = 0; i < ISP2X_CCM_CURVE_NUM; i++)
			c->alp_y[i] = i * 64;
		c->bound_bit = 8;   /* low_bound_pos_bit из донора */
	}
}

static int params_push(struct params_ctx *p, int first)
{
	params_fill(p, first);
	p->buf.bytesused = sizeof(struct isp2x_isp_params_cfg);
	if (!first && p->readback) {
		__atomic_store_n(&p->pending, 1, __ATOMIC_RELEASE);
		while (sem_wait(&p->queued) < 0)
			if (errno != EINTR)
				return -1;
	} else if (xioctl(p->fd, VIDIOC_QBUF, &p->buf) < 0) {
		perror("params QBUF");
		return -1;
	}
	if (!p->started) {
		enum v4l2_buf_type t = V4L2_BUF_TYPE_META_OUTPUT;
		if (xioctl(p->fd, VIDIOC_STREAMON, &t) < 0) {
			perror("params STREAMON");
			return -1;
		}
		p->started = 1;
	}
	if (xioctl(p->fd, VIDIOC_DQBUF, &p->buf) < 0) {
		perror("params DQBUF");
		return -1;
	}
	return 0;
}

static int params_init(struct params_ctx *p)
{
	char dev[64];

	if (find_node("rkisp-input-params", "video", dev, sizeof(dev))) {
		fprintf(stderr, "rkisp-input-params not found\n");
		return -1;
	}
	p->fd = open(dev, O_RDWR);
	if (p->fd < 0) {
		perror("params open");
		return -1;
	}

	struct v4l2_requestbuffers req = {
		.count = 1,
		.type = V4L2_BUF_TYPE_META_OUTPUT,
		.memory = V4L2_MEMORY_MMAP,
	};
	if (xioctl(p->fd, VIDIOC_REQBUFS, &req) < 0) {
		perror("params REQBUFS");
		return -1;
	}
	memset(&p->buf, 0, sizeof(p->buf));
	p->buf.type = V4L2_BUF_TYPE_META_OUTPUT;
	p->buf.memory = V4L2_MEMORY_MMAP;
	p->buf.index = 0;
	if (xioctl(p->fd, VIDIOC_QUERYBUF, &p->buf) < 0) {
		perror("params QUERYBUF");
		return -1;
	}
	p->maplen = p->buf.length;
	p->map = mmap(NULL, p->buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
		      p->fd, p->buf.m.offset);
	if (p->map == MAP_FAILED) {
		perror("params mmap");
		return -1;
	}
	printf("params: %s buf=%u struct=%zu\n", dev, p->buf.length,
	       sizeof(struct isp2x_isp_params_cfg));
	return params_push(p, 1);
}

/* ============== SHM-ринг для приложения (see_sharp.ShmSource) ============== */

#define SHM_PATH  (ispp == 1 ? "/dev/shm/mtv3cam1" : "/dev/shm/mtv3cam")
#define SHM_MAGIC 0x4D335348u          /* в файле little-endian: "HS3M" */
#define SHM_NSLOT 3

struct shm_hdr {                       /* 64 байта, данные сразу за ним */
	uint32_t magic, version;
	uint32_t w, h, stride, fmt;    /* fmt: 0 = NV12 */
	uint32_t nslot, slot_size;
	volatile uint32_t seq;         /* завершённые кадры; последний в (seq-1)%nslot */
	uint32_t ts_ms;                /* CLOCK_MONOTONIC мс последнего кадра */
	uint32_t reserved[6];
};

static struct shm_hdr *shm_hdr;
static uint8_t *shm_data;

static int shm_init(int w, int h, int stride)
{
	uint32_t slot = (uint32_t)stride * h * 3 / 2;
	size_t len = sizeof(struct shm_hdr) + (size_t)slot * SHM_NSLOT;
	int fd = open(SHM_PATH, O_RDWR | O_CREAT, 0666);

	if (fd < 0 || ftruncate(fd, len) < 0) {
		perror("shm open/truncate");
		if (fd >= 0)
			close(fd);
		return -1;
	}
	shm_hdr = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (shm_hdr == MAP_FAILED) {
		perror("shm mmap");
		shm_hdr = NULL;
		return -1;
	}
	memset(shm_hdr, 0, sizeof(*shm_hdr));
	shm_data = (uint8_t *)(shm_hdr + 1);
	shm_hdr->version = 1;
	shm_hdr->w = w;
	shm_hdr->h = h;
	shm_hdr->stride = stride;
	shm_hdr->fmt = 0;
	shm_hdr->nslot = SHM_NSLOT;
	shm_hdr->slot_size = slot;
	__sync_synchronize();
	shm_hdr->magic = SHM_MAGIC;    /* последним — признак готовности хедера */
	printf("shm: %s %dx%d stride=%d slots=%d\n", SHM_PATH, w, h, stride, SHM_NSLOT);
	return 0;
}

static void shm_write(const uint8_t *frame)
{
	struct timespec ts;

	memcpy(shm_data + (size_t)(shm_hdr->seq % SHM_NSLOT) * shm_hdr->slot_size,
	       frame, shm_hdr->slot_size);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	shm_hdr->ts_ms = (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
	__sync_synchronize();          /* данные видимы до инкремента seq */
	shm_hdr->seq++;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
	int W = 2112, H = 1568, target = 110, fps = 30, hz = 50;
	int nframes = 0, bls = 64, awb_en = 1, sat_pct = 130, ccm_sel = 0;
	int shm_en = 0;
	const char *dump = NULL;
	char vdev[64], sdev[64];
	int i, vfd, sfd;

	/* stdout уходит в файл журнала: без построчной буферизации он пуст */
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-w")) W = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-h")) H = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-t")) target = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-f")) fps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--hz")) hz = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-b")) bls = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--awb")) awb_en = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s")) sat_pct = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--ccm")) {
			++i;
			ccm_sel = strcmp(argv[i], "auto") ? atoi(argv[i]) : -1;
		}
		else if (!strcmp(argv[i], "--shm")) shm_en = 1;
		else if (!strcmp(argv[i], "--ispp")) {
			if (++i >= argc || (strcmp(argv[i], "0") && strcmp(argv[i], "1"))) {
				fprintf(stderr, "--ispp requires virtual camera 0 or 1\n");
				return 2;
			}
			ispp = argv[i][0] - '0';
		}
		else if (!strcmp(argv[i], "-n")) nframes = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-o")) dump = argv[++i];
	}

	const char *output = ispp >= 0 ? "rkispp_scale0" : "rkisp_mainpath";
	const char *sensor = ispp == 1 ? "m01_f_ov13850 " : "m00_b_ov13850 ";
	if (find_node(output, "video", vdev, sizeof(vdev)) ||
	    find_node(sensor, "v4l-subdev", sdev, sizeof(sdev))) {
		fprintf(stderr, "nodes not found\n");
		return 1;
	}
	vfd = open(vdev, O_RDWR);
	sfd = open(sdev, O_RDWR);
	if (vfd < 0 || sfd < 0) {
		perror("open");
		return 1;
	}
	printf("%s=%s sensor=%s\n", output, vdev, sdev);

	/* ISP params: BLS + gamma + начальный AWB 1x */
	int sat_code = 128 * sat_pct / 100;
	if (sat_code < 128) sat_code = 128;
	if (sat_code > 255) sat_code = 255;
	struct params_ctx pc = {
		.digital = 1.0, .bls = bls, .gr = 256, .gg = 256, .gb = 256,
		.sat = (uint8_t)sat_code,
	};
	/* CCM-набор (все *_100 из донорского IQ ov13B10) + эталонные WB-гейны
	 * иллюминантов (wbGain из aCcmCof того же xml; r/b, 1x = 1.0). */
	static const struct {
		const char *name;
		float wbr, wbb;
		float m[12];
	} CCM_TBL[6] = {
		{ "off", 0, 0, { 1,0,0, 0,1,0, 0,0,1, 0,0,0 } },
		{ "D65", 2.1881f, 1.3199f,
		  { 1.6418f,-0.6213f,-0.0205f, -0.0999f, 1.4531f,-0.3531f,
		    -0.0476f,-0.5556f, 1.6031f, 0, 0, 0 } },
		{ "A", 1.1605f, 2.1145f,
		  { 1.4581f,-0.3178f,-0.1403f, -0.2060f, 1.3548f,-0.1488f,
		    -0.2420f,-1.1590f, 2.4010f, 0, 0, 0 } },
		{ "D50", 1.7561f, 1.4360f,
		  { 1.5771f,-0.5283f,-0.0488f, -0.1402f, 1.4610f,-0.3208f,
		    -0.0728f,-0.6265f, 1.6993f, 0, 0, 0 } },
		{ "CWF", 1.7640f, 1.9330f,
		  { 1.9018f,-0.9072f, 0.0054f, -0.2272f, 1.3212f,-0.0940f,
		    -0.0698f,-0.7535f, 1.8233f, 0, 0, 0 } },
		{ "TL84", 1.6270f, 1.8665f,
		  { 1.6531f,-0.6380f,-0.0151f, -0.1903f, 1.3728f,-0.1824f,
		    -0.0969f,-0.7617f, 1.8586f, 0, 0, 0 } },
	};
	int ccm_auto = (ccm_sel == -1);
	if (ccm_auto)
		ccm_sel = 1;                  /* старт автоселекта с D65 */
	if (ccm_sel < 0 || ccm_sel > 5)
		ccm_sel = 0;
	pc.ccm_en = (ccm_sel != 0);
	for (i = 0; i < 9; i++)
		pc.ccm_m[i] = (int16_t)lrintf(CCM_TBL[ccm_sel].m[i] * 128.0f);
	for (i = 0; i < 3; i++)
		pc.ccm_o[i] = (int16_t)CCM_TBL[ccm_sel].m[9 + i];
	int ccm_cur = ccm_sel, ccm_cand = ccm_sel, ccm_votes = 0;
	if (params_init(&pc)) {
		if (ispp >= 0)
			return 1;
		fprintf(stderr, "params init failed — работаем на дефолтах ISP\n");
	}

	/* диапазоны сенсора */
	int32_t exp_min = EXP_MIN, exp_max = H + 100, g_min = GAIN_MIN,
		g_max = GAIN_MAX, vblank = 0, qmin, qmax;
	if (!query_range(sfd, V4L2_CID_EXPOSURE, &qmin, &qmax)) {
		exp_min = qmin > EXP_MIN ? qmin : EXP_MIN;
		exp_max = qmax;
	}
	if (!query_range(sfd, V4L2_CID_ANALOGUE_GAIN, &qmin, &qmax)) {
		g_min = qmin;
		g_max = qmax;
	}
	g_ctrl(sfd, V4L2_CID_VBLANK, &vblank);
	/* VTS считается по высоте кадра сенсора, а не выходного: mainpath может
	 * уменьшать кадр (-w/-h), а время строки задаёт режим сенсора. */
	int sensor_h = H;
	struct v4l2_subdev_format sf = { .which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = 0 };
	if (!xioctl(sfd, VIDIOC_SUBDEV_G_FMT, &sf) && sf.format.height > 0)
		sensor_h = sf.format.height;
	else
		fprintf(stderr, "sensor format unknown, VTS from output height\n");
	int vts = sensor_h + (vblank > 0 ? vblank : 40);
	double line_us = 1e6 / (double)fps / (double)vts;
	int flick = hz ? (int)((hz == 50 ? 10000.0 : 8333.0) / line_us + 0.5) : 0;
	printf("exp[%d..%d] gain[%d..%d] sensor_h=%d vts=%d line=%.2fus flick=%d\n",
	       exp_min, exp_max, g_min, g_max, sensor_h, vts, line_us, flick);

	struct readback raw = {0};
	pthread_t feeder;
	int dual = ispp >= 0 && !access("/sys/bus/platform/devices/rkisp-vir1/video4linux", F_OK);
	if (dual && raw_init(&raw, sf.format.width, sf.format.height)) {
		perror("raw init");
		return 1;
	}
	/* формат и буферы MP */
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
	fmt.fmt.pix_mp.width = W;
	fmt.fmt.pix_mp.height = H;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
	fmt.fmt.pix_mp.num_planes = 1;
	if (xioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("S_FMT");
		return 1;
	}
	W = fmt.fmt.pix_mp.width;
	H = fmt.fmt.pix_mp.height;
	int stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	if (ispp >= 0 && (fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 ||
	    fmt.fmt.pix_mp.num_planes != 1 || stride < W || W <= 0 || H <= 0 ||
	    fmt.fmt.pix_mp.plane_fmt[0].sizeimage < (size_t)stride * H * 3 / 2)) {
		fprintf(stderr, "Unexpected ISPP format or plane size\n");
		return 1;
	}
	printf("negotiated %dx%d stride=%d\n", W, H, stride);

	if (shm_en && shm_init(W, H, stride))
		return 1;

	struct v4l2_requestbuffers req = {
		.count = NBUF,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
		.memory = V4L2_MEMORY_MMAP,
	};
	if (xioctl(vfd, VIDIOC_REQBUFS, &req) < 0) {
		perror("REQBUFS");
		return 1;
	}
	void *map[NBUF];
	size_t maplen[NBUF];
	for (i = 0; i < (int)req.count; i++) {
		struct v4l2_plane pl[1];
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		memset(pl, 0, sizeof(pl));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.m.planes = pl;
		b.length = 1;
		if (xioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF");
			return 1;
		}
		maplen[i] = pl[0].length;
		map[i] = mmap(NULL, pl[0].length, PROT_READ | PROT_WRITE,
			      MAP_SHARED, vfd, pl[0].m.mem_offset);
		if (map[i] == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		if (xioctl(vfd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF");
			return 1;
		}
	}
	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(vfd, VIDIOC_STREAMON, &t) < 0) {
		perror("STREAMON");
		return 1;
	}

	if (dual) {
		raw.params = &pc;
		pc.readback = 1;
		if (sem_init(&pc.queued, 0, 0))
			return 1;
	}
	if (dual && pthread_create(&feeder, NULL, raw_feed, &raw))
		return 1;
	int32_t cur_exp = exp_max / 2, cur_gain = g_min * 2;
	s_ctrl(sfd, V4L2_CID_ANALOGUE_GAIN, cur_gain);
	s_ctrl(sfd, V4L2_CID_EXPOSURE, cur_exp);

	FILE *df = dump ? fopen(dump, "w") : NULL;
	int settle = SETTLE, frame = 0;
	struct mtv3_sensor control = { .awb = awb_en, .ae = 1, .target = target };
	uint32_t hist[256];

	while (nframes == 0 || frame < nframes) {
		struct v4l2_plane pl[1];
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		memset(pl, 0, sizeof(pl));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.m.planes = pl;
		b.length = 1;
		if (xioctl(vfd, VIDIOC_DQBUF, &b) < 0) {
			perror("DQBUF");
			break;
		}
		frame++;

		const uint8_t *y = map[b.index];
		const uint8_t *uv = y + (size_t)stride * H;

		/* ---- AE: гистограмма Y ---- */
		uint32_t n = 0;
		memset(hist, 0, sizeof(hist));
		for (int r = 0; r < H; r += 8) {
			const uint8_t *row = y + (size_t)r * stride;
			for (int c = 0; c < W; c += 8) {
				hist[row[c]]++;
				n++;
			}
		}
		uint32_t acc = 0;
		uint64_t ysum = 0;
		int med = -1, p99 = 255;
		for (i = 0; i < 256; i++) {
			ysum += (uint64_t)i * hist[i];
			acc += hist[i];
			if (med < 0 && acc * 2 >= n) med = i;
			if (p99 == 255 && acc * 100 >= n * 99) p99 = i;
		}
		int mean = (int)(ysum / n);

		if (df && frame % 30 == 0)
			fwrite(y, 1, (size_t)stride * H * 3 / 2, df);

		if (shm_en)
			shm_write(y);

		double digital = pc.digital;
		uint16_t old_r = pc.gr, old_g = pc.gg, old_b = pc.gb;
		if (shm_en && frame % 6 == 1) {
			struct mtv3_sensor next;
			if (mtv3_read_sensor(MTV3_CONTROL_PATH, ispp == 1, &next)) {
				if (next.awb != control.awb) {
					pc.gg = 256;
					ccm_votes = 0;
				}
				if (next.ae != control.ae) settle = SETTLE;
				control = next;
			}
		}
		if (!control.awb && control.red) {
			pc.gr = control.red;
			pc.gg = control.green;
			pc.gb = control.blue;
		}
		if (!control.ae) {
			int ne = mtv3_exposure_lines(control.exposure_us, line_us, exp_min, exp_max);
			int ng = control.gain < g_min ? g_min : control.gain > g_max ? g_max : control.gain;
			digital = control.digital_pct / 100.0;
			if (frame % 6 == 1 && (ne != cur_exp || ng != cur_gain)) {
				if (s_ctrl(sfd, V4L2_CID_ANALOGUE_GAIN, ng) ||
				    s_ctrl(sfd, V4L2_CID_EXPOSURE, ne)) {
					perror("manual exposure");
				} else {
					cur_gain = ng;
					cur_exp = ne;
					printf("Manual exposure: %d lines, gain %d\n", ne, ng);
				}
			}
		} else if (settle > 0) {
			settle--;
		} else {
			/* low-key сцена: медиана вырождается в 0-1, переходим на mean */
			int metric = med, tgt = control.target;
			if (med < 10) {
				metric = mean;
				tgt = control.target / 2;
			}
			double ratio;
			if (p99 > 250)         ratio = 0.70;
			else if (metric < 1)   ratio = 1.50;
			else                   ratio = (double)tgt / (double)metric;
			ratio = pow(ratio, 0.6);   /* демпфирование против limit-cycle */
			if (ratio > 1.5)  ratio = 1.5;
			if (ratio < 0.66) ratio = 0.66;

			if (ratio > 1 && p99 >= 235)
				ratio = 1;
			if (ratio < 0.91 && digital > 1) {
				digital = fmax(1.0, digital * ratio);
			} else if (ratio > 1.09 || ratio < 0.91) {
				double ev = (double)cur_exp * (double)cur_gain * ratio;
				int32_t ne = (int32_t)(ev / (double)(g_min * 2));
				/* сначала предел, потом кратность периоду мерцания:
				 * иначе максимум экспозиции оказывался некратным */
				if (ne > exp_max - 8) ne = exp_max - 8;
				if (flick && ne > flick)
					ne = (ne / flick) * flick;
				if (ne < exp_min) ne = exp_min;
				int32_t ng = (int32_t)(ev / (double)ne);
				if (ng < g_min) ng = g_min;
				if (ng > g_max) ng = g_max;
				/* Boost only after reaching the flicker-safe sensor limit. */
				if (pc.started && ne == cur_exp && cur_gain == g_max && ratio > 1)
					digital = fmin(5.0, digital * fmin(1.25, ratio));
				if (ne != cur_exp || ng != cur_gain) {
					s_ctrl(sfd, V4L2_CID_ANALOGUE_GAIN, ng);
					s_ctrl(sfd, V4L2_CID_EXPOSURE, ne);
					printf("AE  f%05d med=%d p99=%d -> exp=%d gain=%d\n",
					       frame, med, p99, ne, ng);
					cur_exp = ne;
					cur_gain = ng;
					settle = SETTLE;
				}
			}
		}

		/* ---- AWB gray-world: раз в AWB_PERIOD кадров ---- */
		if (control.awb && pc.started && frame % 5 == 0 && med > 10) {
			/* robust gray-world: насыщенные зоны (цветные объекты)
			 * не голосуют; при вырожденной выборке (весь кадр со
			 * сдвигом — старт на тёплом свете) fallback на общее среднее */
			uint64_t su = 0, sv = 0, sua = 0, sva = 0;
			uint32_t cnt = 0, cnta = 0;
			for (int r = 0; r < H / 2; r += 8) {
				const uint8_t *uvrow = uv + (size_t)r * stride;
				const uint8_t *yrow = y + (size_t)(2 * r) * stride;
				for (int c = 0; c < W; c += 16) {
					uint8_t yy = yrow[c];
					if (yy < 30 || yy > 220)
						continue;      /* тени/клип не голосуют */
					int du = (int)uvrow[c] - 128;
					int dv = (int)uvrow[c + 1] - 128;
					sua += uvrow[c];
					sva += uvrow[c + 1];
					cnta++;
					if (du * du + dv * dv > 40 * 40)
						continue;      /* цветные объекты не голосуют */
					su += uvrow[c];        /* U (Cb) */
					sv += uvrow[c + 1];    /* V (Cr) */
					cnt++;
				}
			}
			if (cnt < cnta / 8) {          /* фильтр съел всё — общий сдвиг */
				su = sua; sv = sva; cnt = cnta;
			}
			if (cnt > 500) {
				double mu = (double)su / cnt, mv = (double)sv / cnt;
				double eu = (mu - 128.0) / 128.0;  /* >0: избыток синего */
				double ev2 = (mv - 128.0) / 128.0; /* >0: избыток красного */
				double emax = fabs(eu) > fabs(ev2) ? fabs(eu) : fabs(ev2);
				int go = emax > 0.04 || frame % AWB_PERIOD == 0;
				if (go && emax > 0.01) {
					double kk = emax > 0.04 ? 1.2 : 0.7;  /* быстрая фаза / точная фаза */
					/* BT.601 R-G and B-G errors relative to green. */
					double nr = pc.gr * (1.0 - kk * (ev2 + 0.163 * eu));
					double nb = pc.gb * (1.0 - kk * (eu + 0.338 * ev2));
					if (nr < AWB_MIN) nr = AWB_MIN;
					if (nr > AWB_MAX) nr = AWB_MAX;
					if (nb < AWB_MIN) nb = AWB_MIN;
					if (nb > AWB_MAX) nb = AWB_MAX;
					pc.gr = (uint16_t)lrint(nr);
					pc.gb = (uint16_t)lrint(nb);
					/* очень тёплый свет: b на упоре, синевы не хватает
					 * (eu<0) — балансируем опусканием зелёного;
					 * возвращаем к 256, когда свет позволяет */
					if (nb >= AWB_MAX - 1 && eu < -0.03) {
						double ngg = pc.gg * (1.0 + 0.5 * eu);
						if (ngg < AWB_G_MIN) ngg = AWB_G_MIN;
						pc.gg = (uint16_t)ngg;
					} else if (pc.gg < 256 && eu > -0.01) {
						double ngg = pc.gg * 1.05;
						if (ngg > 256) ngg = 256;
						pc.gg = (uint16_t)ngg;
					}
					if (old_r != pc.gr || old_g != pc.gg || old_b != pc.gb)
						printf("AWB f%05d U=%.1f V=%.1f -> r=%d g=%d b=%d\n",
						       frame, mu, mv, pc.gr, pc.gg, pc.gb);
				}
			}
		}

		/* ---- CCM-автоселект: иллюминант с ближайшим wbGain ---- */
		if (ccm_auto && pc.started && frame % 30 == 0 && med > 10) {
			double r = (double)pc.gr / pc.gg, bb = (double)pc.gb / pc.gg;
			int best = ccm_cur;
			double bd = 1e9;
			for (int s = 1; s <= 5; s++) {
				if (CCM_TBL[s].wbr <= 0)
					continue;
				double dr = log(r / CCM_TBL[s].wbr);
				double db = log(bb / CCM_TBL[s].wbb);
				double d = dr * dr + db * db;
				if (d < bd) { bd = d; best = s; }
			}
			if (best == ccm_cur) {
				ccm_votes = 0;
			} else if (best != ccm_cand) {
				ccm_cand = best;
				ccm_votes = 1;
			} else if (++ccm_votes >= 3) {      /* гистерезис ~3 c */
				for (i = 0; i < 9; i++)
					pc.ccm_m[i] = (int16_t)lrintf(CCM_TBL[best].m[i] * 128.0f);
				pc.ccm_update = 1;
				printf("CCM f%05d -> %s (r=%.2f b=%.2f)\n",
					       frame, CCM_TBL[best].name, r, bb);
				ccm_cur = best;
				ccm_votes = 0;
			}
		}

		int digital_changed = digital != pc.digital;
		if (digital_changed) {
			pc.digital = digital;
			settle = SETTLE;
			printf("AE  f%05d med=%d p99=%d digital=%.2f\n", frame, med, p99, digital);
		}
		if (pc.started && (old_r != pc.gr || old_g != pc.gg || old_b != pc.gb ||
				   pc.ccm_update || digital_changed) && params_push(&pc, 0))
			return 1;

		if (xioctl(vfd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF");
			break;
		}
	}

	if (dual) {
		pthread_cancel(feeder);
		pthread_join(feeder, NULL);
		int tx = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, rx = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		xioctl(raw.tx, VIDIOC_STREAMOFF, &tx);
		xioctl(raw.rx, VIDIOC_STREAMOFF, &rx);
	}
	xioctl(vfd, VIDIOC_STREAMOFF, &t);
	for (i = 0; i < (int)req.count; i++)
		munmap(map[i], maplen[i]);
	if (df)
		fclose(df);
	close(vfd);
	close(sfd);
	if (pc.fd > 0)
		close(pc.fd);
	return 0;
}
