/*
 * rknn_fb_detect —— RV1106 摄像头实时画面 + NPU 人脸检测框 + RGB 屏显示（纯用户态）
 *
 * 链路：
 *   VI(SC3336, NV12) --每帧--> CPU NV12 -> XRGB8888 --> /dev/fb0（画面）
 *                    \--按需发布最近一帧快照--> 推理线程：
 *                         NV12 -> 640x640 RGB888（CPU 最近邻拉伸）-> RKNN 零拷贝推理
 *                         -> yolov5 解码 + NMS -> 结果回映射到屏幕坐标
 *    取帧线程在写完画面后再把框叠加到 fb0 上，画面刷新不被推理阻塞。
 *
 * 运行前先停掉占用摄像头/屏幕的进程：
 *   killall lvgl_app_v9 cam_fb_player mpi_verify rknn_verify
 */
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rknn_api.h"
#include "sample_comm.h"

#include "fb_display.h"

#define DEFAULT_MODEL "/userdata/yolov5n-face-rv1106.rknn"

/* yolov5n-face：每个 anchor 属性数 = 4(box) + 1(obj) + 10(5 个关键点) + 1(cls)
 * 输出 48 通道 = 3 anchor x 16，人脸类别分在偏移 15（单类别模型） */
#define PROP_BOX_SIZE 16
#define PROP_CLS_IDX  15
#define NMS_THRESH    0.5f
#define BOX_THRESH    0.5f /* 默认置信度阈值，可用 -t 覆盖 */
#define MAX_FACES     32
#define MAX_CANDS     512
#define BOX_LINE_W    4

static const int g_anchor[3][6] = {
    {4, 5, 8, 10, 13, 16},
    {23, 29, 43, 55, 73, 105},
    {146, 217, 231, 300, 335, 433},
};

typedef struct {
	float x1, y1, x2, y2; /* 模型输入坐标（如 640x640） */
	float prob;
} det_t;

typedef struct {
	int count;
	det_t det[MAX_FACES];
} det_list_t;

/* 取帧线程 -> 推理线程 的单帧快照（双缓冲，锁内只做拷贝） */
typedef struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	uint8_t *slot[2];
	size_t bytes;
	int latest; /* -1 表示还没有可用的帧 */
	int write_slot;
	uint64_t seq;
} snap_t;

static volatile int g_quit = 0;
static volatile int g_snap_done = 0; /* 推理线程已消费的快照数，用于背压 */

static snap_t g_snap;
static pthread_mutex_t g_det_lock = PTHREAD_MUTEX_INITIALIZER;
static det_list_t g_det; /* 最近一次检测结果 */

/* 摄像头/模型尺寸 */
static int g_cam_w, g_cam_h;
static int g_model_w, g_model_h;
static int g_vir_w, g_vir_h; /* VI 帧实际 stride 尺寸 */
static float g_box_thresh = BOX_THRESH;

/* 固定点 BT.601 色度表 */
static int32_t g_rv[256], g_gu[256], g_gv[256], g_bu[256];

static void color_tab_init(void) {
	int i;
	for (i = 0; i < 256; i++) {
		int c = i - 128;
		g_rv[i] = 409 * c;
		g_gu[i] = -100 * c;
		g_gv[i] = -208 * c;
		g_bu[i] = 516 * c;
	}
}

static inline uint8_t clamp8(int v) {
	if (v < 0)
		return 0;
	if (v > 255)
		return 255;
	return (uint8_t)v;
}

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

static double now_ms_f(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static void sig_handler(int sig) {
	(void)sig;
	g_quit = 1;
}

/* ---------- CPU 最近邻：NV12 -> 模型输入 RGB888（写入 RKNN 输入 tensor 内存） ---------- */
typedef struct {
	int in_w, in_h;
	int row_stride; /* 模型输入一行字节数（含 stride） */
	int *xmap;      /* 模型列 -> 摄像头列 */
	int *ymap;      /* 模型行 -> 摄像头行 */
	uint8_t *dst;   /* 输入 tensor 的 virt_addr */
} conv_t;

static conv_t g_conv;

static void convert_to_model_input(const uint8_t *nv12, int y_stride, int uv_stride) {
	const uint8_t *uv_base = nv12 + (size_t)y_stride * (size_t)g_vir_h;
	int my, mx;

	for (my = 0; my < g_conv.in_h; my++) {
		const uint8_t *yrow = nv12 + (size_t)g_conv.ymap[my] * (size_t)y_stride;
		const uint8_t *uvrow = uv_base + (size_t)(g_conv.ymap[my] >> 1) * (size_t)uv_stride;
		uint8_t *orow = g_conv.dst + (size_t)my * (size_t)g_conv.row_stride;
		for (mx = 0; mx < g_conv.in_w; mx++) {
			int sx = g_conv.xmap[mx];
			int u = uvrow[(sx >> 1) << 1];
			int v = uvrow[((sx >> 1) << 1) + 1];
			int yv = yrow[sx] * 298 - 4768;
			uint8_t *p = orow + mx * 3;
			p[0] = clamp8((yv + g_rv[v]) >> 8);
			p[1] = clamp8((yv + g_gu[u] + g_gv[v]) >> 8);
			p[2] = clamp8((yv + g_bu[u]) >> 8);
		}
	}
}
/* ---------- RKNN：零拷贝（rknn_create_mem + rknn_set_io_mem） ---------- */
typedef struct {
	rknn_context ctx;
	rknn_tensor_attr in_attr;
	rknn_tensor_attr out_attr[3];
	int n_out;
	rknn_tensor_mem *in_mem;
	rknn_tensor_mem *out_mem[3];
} model_t;

static model_t g_model;

static const char *err_str(int ret) {
	switch (ret) {
	case RKNN_SUCC:
		return "成功";
	case RKNN_ERR_FAIL:
		return "执行失败";
	case RKNN_ERR_TIMEOUT:
		return "超时";
	case RKNN_ERR_DEVICE_UNAVAILABLE:
		return "NPU 设备不可用";
	case RKNN_ERR_MALLOC_FAIL:
		return "内存分配失败";
	case RKNN_ERR_PARAM_INVALID:
		return "参数无效";
	case RKNN_ERR_MODEL_INVALID:
		return "模型无效/版本不匹配";
	case RKNN_ERR_CTX_INVALID:
		return "上下文无效";
	case RKNN_ERR_INPUT_INVALID:
		return "输入无效";
	case RKNN_ERR_OUTPUT_INVALID:
		return "输出无效";
	default:
		return "未知错误码";
	}
}

static int model_init(const char *path) {
	FILE *fp;
	long size;
	void *data;
	rknn_sdk_version ver;
	rknn_input_output_num io_num;
	int ret, i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&g_model, 0, sizeof(g_model));

	fp = fopen(path, "rb");
	if (!fp) {
		printf("[det] [错误] 打开模型 %s 失败\n", path);
		return -1;
	}
	fseek(fp, 0, SEEK_END);
	size = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	data = malloc((size_t)size);
	if (!data) {
		printf("[det] [错误] 申请 %ld 字节读模型失败\n", size);
		fclose(fp);
		return -1;
	}
	if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
		printf("[det] [错误] 读取模型内容失败\n");
		free(data);
		fclose(fp);
		return -1;
	}
	fclose(fp);

	ret = rknn_init(&g_model.ctx, data, (uint32_t)size, 0, NULL);
	free(data);
	if (ret != RKNN_SUCC) {
		printf("[det] [错误] rknn_init 返回 %d（%s）\n", ret, err_str(ret));
		return -1;
	}

	memset(&ver, 0, sizeof(ver));
	if (rknn_query(g_model.ctx, RKNN_QUERY_SDK_VERSION, &ver, sizeof(ver)) == RKNN_SUCC)
		printf("[det] RKNN runtime %s / 驱动 %s\n", ver.api_version, ver.drv_version);

	memset(&io_num, 0, sizeof(io_num));
	if (rknn_query(g_model.ctx, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num)) != RKNN_SUCC) {
		printf("[det] [错误] 查询输入输出数量失败\n");
		goto fail;
	}
	if (io_num.n_output < 3) {
		printf("[det] [错误] 输出个数 %u 与 yolov5 三层结构不符\n", io_num.n_output);
		goto fail;
	}
	g_model.n_out = 3;

	/* 输入：NATIVE 查询后自己声明 NHWC + UINT8 */
	memset(&g_model.in_attr, 0, sizeof(g_model.in_attr));
	g_model.in_attr.index = 0;
	if (rknn_query(g_model.ctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &g_model.in_attr,
	               sizeof(g_model.in_attr)) != RKNN_SUCC) {
		printf("[det] [错误] 查询 NATIVE 输入属性失败\n");
		goto fail;
	}
	g_model.in_attr.type = RKNN_TENSOR_UINT8;
	g_model.in_attr.fmt = RKNN_TENSOR_NHWC;
	g_model.in_mem = rknn_create_mem(g_model.ctx, g_model.in_attr.size_with_stride);
	if (!g_model.in_mem) {
		printf("[det] [错误] 输入 tensor 申请 %u 字节失败\n", g_model.in_attr.size_with_stride);
		goto fail;
	}
	ret = rknn_set_io_mem(g_model.ctx, g_model.in_mem, &g_model.in_attr);
	if (ret != RKNN_SUCC) {
		printf("[det] [错误] rknn_set_io_mem(输入) 返回 %d（%s）\n", ret, err_str(ret));
		goto fail;
	}

	g_model_w = (int)g_model.in_attr.dims[2];
	g_model_h = (int)g_model.in_attr.dims[1];
	printf("[det] 模型输入 %dx%dx%d，tensor 字节数 %u\n", g_model_w, g_model_h,
	       (int)g_model.in_attr.dims[3], g_model.in_attr.size_with_stride);

	for (i = 0; i < g_model.n_out; i++) {
		memset(&g_model.out_attr[i], 0, sizeof(g_model.out_attr[i]));
		g_model.out_attr[i].index = i;
		if (rknn_query(g_model.ctx, RKNN_QUERY_NATIVE_NHWC_OUTPUT_ATTR, &g_model.out_attr[i],
		               sizeof(g_model.out_attr[i])) != RKNN_SUCC) {
			printf("[det] [错误] 查询输出 %d 属性失败\n", i);
			goto fail;
		}
		g_model.out_mem[i] = rknn_create_mem(g_model.ctx, g_model.out_attr[i].size_with_stride);
		if (!g_model.out_mem[i]) {
			printf("[det] [错误] 输出 %d 申请 %u 字节失败\n", i,
			       g_model.out_attr[i].size_with_stride);
			goto fail;
		}
		ret = rknn_set_io_mem(g_model.ctx, g_model.out_mem[i], &g_model.out_attr[i]);
		if (ret != RKNN_SUCC) {
			printf("[det] [错误] rknn_set_io_mem(输出 %d) 返回 %d（%s）\n", i, ret, err_str(ret));
			goto fail;
		}
		printf("[det] 输出[%d] %ux%u 通道 %u，zp=%d scale=%f\n", i, g_model.out_attr[i].dims[1],
		       g_model.out_attr[i].dims[2], g_model.out_attr[i].dims[3], g_model.out_attr[i].zp,
		       g_model.out_attr[i].scale);
	}

	printf("[det] RKNN 零拷贝内存就绪，模型 %s 加载完成\n", path);
	return 0;

fail:
	for (i = 0; i < g_model.n_out; i++) {
		if (g_model.out_mem[i])
			rknn_destroy_mem(g_model.ctx, g_model.out_mem[i]);
	}
	if (g_model.in_mem)
		rknn_destroy_mem(g_model.ctx, g_model.in_mem);
	rknn_destroy(g_model.ctx);
	return -1;
}

static void model_deinit(void) {
	int i;
	for (i = 0; i < g_model.n_out; i++) {
		if (g_model.out_mem[i])
			rknn_destroy_mem(g_model.ctx, g_model.out_mem[i]);
	}
	if (g_model.in_mem)
		rknn_destroy_mem(g_model.ctx, g_model.in_mem);
	if (g_model.ctx)
		rknn_destroy(g_model.ctx);
}

/* ---------- 后处理：yolov5 解码 + NMS（算法与阈值沿用官方 capture_ai demo） ---------- */
static float sigmoid(float x) {
	return 1.0f / (1.0f + expf(-x));
}

static float deqnt_affine_to_f32(int8_t qnt, int32_t zp, float scale) {
	return ((float)qnt - (float)zp) * scale;
}

static int decode_layer(const int8_t *in, const int *anc, int gh, int gw, int stride_x, int stride_y,
                        int32_t zp, float scale, det_t *cand, int max_cand) {
	int a, i, j, count = 0;

	for (a = 0; a < 3 && count < max_cand; a++) {
		for (i = 0; i < gh && count < max_cand; i++) {
			for (j = 0; j < gw && count < max_cand; j++) {
				int base = (PROP_BOX_SIZE * 3) * (i * gw + j) + PROP_BOX_SIZE * a;
				float obj_conf = sigmoid(deqnt_affine_to_f32(in[base + 4], zp, scale));
				float cls_conf;
				float bx, by, bw, bh;

				if (obj_conf < g_box_thresh)
					continue;
				cls_conf = sigmoid(deqnt_affine_to_f32(in[base + PROP_CLS_IDX], zp, scale));
				if (cls_conf < g_box_thresh)
					continue;

				bx = sigmoid(deqnt_affine_to_f32(in[base + 0], zp, scale)) * 2.0f - 0.5f;
				by = sigmoid(deqnt_affine_to_f32(in[base + 1], zp, scale)) * 2.0f - 0.5f;
				bw = sigmoid(deqnt_affine_to_f32(in[base + 2], zp, scale)) * 2.0f;
				bh = sigmoid(deqnt_affine_to_f32(in[base + 3], zp, scale)) * 2.0f;

				bx = (bx + (float)j) * (float)stride_x;
				by = (by + (float)i) * (float)stride_y;
				bw = bw * bw * (float)anc[a * 2];
				bh = bh * bh * (float)anc[a * 2 + 1];

				cand[count].x1 = bx - bw / 2.0f;
				cand[count].y1 = by - bh / 2.0f;
				cand[count].x2 = bx + bw / 2.0f;
				cand[count].y2 = by + bh / 2.0f;
				cand[count].prob = obj_conf * cls_conf;
				count++;
			}
		}
	}
	return count;
}

static int cmp_prob_desc(const void *pa, const void *pb) {
	float a = ((const det_t *)pa)->prob;
	float b = ((const det_t *)pb)->prob;
	if (a < b)
		return 1;
	if (a > b)
		return -1;
	return 0;
}
static void post_process(det_list_t *out) {
	det_t cand[MAX_CANDS];
	int n = 0, i, j, layer;

	out->count = 0;

	for (layer = 0; layer < g_model.n_out; layer++) {
		rknn_tensor_attr *oa = &g_model.out_attr[layer];
		int gh = (int)oa->dims[1];
		int gw = (int)oa->dims[2];
		int stride_x = gh > 0 ? g_model_w / gw : 0;
		int stride_y = gh > 0 ? g_model_h / gh : 0;
		int8_t *data = (int8_t *)g_model.out_mem[layer]->virt_addr;

		if (!data || gh <= 0 || gw <= 0 || stride_x <= 0 || stride_y <= 0)
			continue;
		n += decode_layer(data, g_anchor[layer], gh, gw, stride_x, stride_y, oa->zp, oa->scale,
		                  cand + n, MAX_CANDS - n);
	}
	if (n <= 0)
		return;

	qsort(cand, (size_t)n, sizeof(det_t), cmp_prob_desc);

	/* NMS：按置信度从高到低，抑制 IoU 超阈值的低分框 */
	for (i = 0; i < n && out->count < MAX_FACES; i++) {
		int keep = 1;
		for (j = 0; j < i; j++) {
			if (!(cand[j].prob > 0.0f)) /* 已被抑制的置 0 */
				continue;
			{
				float x1 = fmaxf(cand[i].x1, cand[j].x1);
				float y1 = fmaxf(cand[i].y1, cand[j].y1);
				float x2 = fminf(cand[i].x2, cand[j].x2);
				float y2 = fminf(cand[i].y2, cand[j].y2);
				float inter = fmaxf(0.0f, x2 - x1) * fmaxf(0.0f, y2 - y1);
				float area_i = (cand[i].x2 - cand[i].x1) * (cand[i].y2 - cand[i].y1);
				float area_j = (cand[j].x2 - cand[j].x1) * (cand[j].y2 - cand[j].y1);
				float uni = area_i + area_j - inter;
				if (uni > 0.0f && inter / uni > NMS_THRESH) {
					keep = 0;
					break;
				}
			}
		}
		if (keep)
			out->det[out->count++] = cand[i];
		else
			cand[i].prob = 0.0f;
	}
}

/* ---------- 快照发布（取帧线程调用，推理线程消费） ---------- */
static void publish_frame(const uint8_t *base) {
	int slot;

	pthread_mutex_lock(&g_snap.lock);
	slot = g_snap.write_slot;
	memcpy(g_snap.slot[slot], base, g_snap.bytes);
	g_snap.latest = slot;
	g_snap.write_slot = slot ^ 1;
	g_snap.seq++;
	pthread_cond_signal(&g_snap.cond);
	pthread_mutex_unlock(&g_snap.lock);
}

/* ---------- 推理线程：等新快照 -> 转换 -> 推理 -> 后处理 ---------- */
static void *infer_thread(void *arg) {
	uint8_t *local;
	uint64_t seen = 0;
	int inf_frames = 0;
	double inf_ms_sum = 0.0;
	uint64_t t_stat = now_ms();

	(void)arg;
	local = (uint8_t *)malloc(g_snap.bytes);
	if (!local) {
		printf("[det] [错误] 推理线程申请 %zu 字节失败\n", g_snap.bytes);
		return NULL;
	}

	while (!g_quit) {
		int slot;
		double t0, dt;
		det_list_t r;
		int i;

		pthread_mutex_lock(&g_snap.lock);
		while (!g_quit && g_snap.seq == seen)
			pthread_cond_wait(&g_snap.cond, &g_snap.lock);
		if (g_quit) {
			pthread_mutex_unlock(&g_snap.lock);
			break;
		}
		slot = g_snap.latest;
		memcpy(local, g_snap.slot[slot], g_snap.bytes);
		seen = g_snap.seq;
		g_snap_done++;
		pthread_mutex_unlock(&g_snap.lock);

		t0 = now_ms_f();
		convert_to_model_input(local, g_vir_w, g_vir_w);
		if (rknn_run(g_model.ctx, NULL) != RKNN_SUCC) {
			printf("[det] [错误] rknn_run 失败\n");
			continue;
		}
		memset(&r, 0, sizeof(r));
		post_process(&r);
		dt = now_ms_f() - t0;

		pthread_mutex_lock(&g_det_lock);
		g_det = r;
		pthread_mutex_unlock(&g_det_lock);

		inf_frames++;
		inf_ms_sum += dt;

		printf("[det] 推理 #%d：检测到 %d 张人脸，耗时 %.1f ms\n", inf_frames, r.count, dt);
		for (i = 0; i < r.count; i++) {
			printf("[det]   人脸[%d] 置信度 %.2f 画面坐标 (%d,%d)-(%d,%d)\n", i,
			       r.det[i].prob, (int)(r.det[i].x1 * g_cam_w / g_model_w),
			       (int)(r.det[i].y1 * g_cam_h / g_model_h),
			       (int)(r.det[i].x2 * g_cam_w / g_model_w),
			       (int)(r.det[i].y2 * g_cam_h / g_model_h));
		}

		if (now_ms() - t_stat >= 2000) {
			printf("[det] 推理帧率 %.1f fps，平均耗时 %.1f ms/次\n",
			       inf_frames * 1000.0 / (double)(now_ms() - t_stat), inf_ms_sum / inf_frames);
			inf_frames = 0;
			inf_ms_sum = 0.0;
			t_stat = now_ms();
		}
	}

	free(local);
	return NULL;
}

/* ---------- 把最近一次检测结果画到 fb（线宽 4px） ---------- */
static void draw_detections(fb_display_t *fb) {
	det_list_t d;
	int off_x = 0, off_y = 0, disp_w = 0, disp_h = 0;
	int i;

	fb_get_view(fb, &off_x, &off_y, &disp_w, &disp_h);
	if (disp_w <= 0 || disp_h <= 0)
		return;

	pthread_mutex_lock(&g_det_lock);
	d = g_det;
	pthread_mutex_unlock(&g_det_lock);

	for (i = 0; i < d.count; i++) {
		int x1 = off_x + (int)(d.det[i].x1 * (float)disp_w / (float)g_model_w);
		int x2 = off_x + (int)(d.det[i].x2 * (float)disp_w / (float)g_model_w);
		int y1 = off_y + (int)(d.det[i].y1 * (float)disp_h / (float)g_model_h);
		int y2 = off_y + (int)(d.det[i].y2 * (float)disp_h / (float)g_model_h);
		int w, h;

		if (x1 < 0)
			x1 = 0;
		if (y1 < 0)
			y1 = 0;
		if (x2 > fb_width(fb) - 1)
			x2 = fb_width(fb) - 1;
		if (y2 > fb_height(fb) - 1)
			y2 = fb_height(fb) - 1;
		w = x2 - x1 + 1;
		h = y2 - y1 + 1;
		if (w < 4 || h < 4)
			continue;

		/* 红色边框 */
		fb_fill_rect(fb, x1, y1, w, BOX_LINE_W, 0xff0000);
		fb_fill_rect(fb, x1, y2 - BOX_LINE_W + 1, w, BOX_LINE_W, 0xff0000);
		fb_fill_rect(fb, x1, y1, BOX_LINE_W, h, 0xff0000);
		fb_fill_rect(fb, x2 - BOX_LINE_W + 1, y1, BOX_LINE_W, h, 0xff0000);
	}
}
static int snapshot_idle(void) {
	int idle;
	pthread_mutex_lock(&g_snap.lock);
	idle = (g_snap.seq == (uint64_t)g_snap_done);
	pthread_mutex_unlock(&g_snap.lock);
	return idle;
}

/* 首帧到来后才知道 VI 的真实 stride 尺寸，这里按它申请快照并起推理线程 */
static int snapshot_start(int vw, int vh, pthread_t *tid) {
	size_t bytes = (size_t)vw * (size_t)vh * 3 / 2;
	int i;

	g_vir_w = vw;
	g_vir_h = vh;

	g_snap.slot[0] = (uint8_t *)malloc(bytes);
	g_snap.slot[1] = (uint8_t *)malloc(bytes);
	if (!g_snap.slot[0] || !g_snap.slot[1]) {
		printf("[det] [错误] 申请两帧快照（%zu 字节 x2）失败\n", bytes);
		return -1;
	}
	g_snap.bytes = bytes;
	g_snap.latest = -1;
	g_snap.write_slot = 0;
	g_snap.seq = 0;
	pthread_mutex_init(&g_snap.lock, NULL);
	pthread_cond_init(&g_snap.cond, NULL);

	/* 模型输入映射表：模型坐标 <- 摄像头坐标（拉伸，无保持比例） */
	g_conv.in_w = g_model_w;
	g_conv.in_h = g_model_h;
	g_conv.dst = (uint8_t *)g_model.in_mem->virt_addr;
	{
		size_t need = (size_t)g_model_w * g_model_h * 3;
		g_conv.row_stride = g_model_w * 3;
		if (g_model.in_attr.size_with_stride > need &&
		    g_model.in_attr.size_with_stride % (uint32_t)g_model_h == 0)
			g_conv.row_stride = (int)(g_model.in_attr.size_with_stride / (uint32_t)g_model_h);
	}
	g_conv.xmap = (int *)malloc(sizeof(int) * (size_t)g_model_w);
	g_conv.ymap = (int *)malloc(sizeof(int) * (size_t)g_model_h);
	if (!g_conv.xmap || !g_conv.ymap) {
		printf("[det] [错误] 申请坐标映射表失败\n");
		return -1;
	}
	for (i = 0; i < g_model_w; i++)
		g_conv.xmap[i] = i * g_cam_w / g_model_w;
	for (i = 0; i < g_model_h; i++)
		g_conv.ymap[i] = i * g_cam_h / g_model_h;

	if (pthread_create(tid, NULL, infer_thread, NULL) != 0) {
		printf("[det] [错误] 创建推理线程失败\n");
		return -1;
	}
	printf("[det] 推理线程已启动（快照 %dx%d，模型输入 %dx%d，RGB 行字节 %d）\n", vw, vh,
	       g_model_w, g_model_h, g_conv.row_stride);
	return 0;
}

static void usage(const char *name) {
	printf("用法: %s [选项]\n", name);
	printf("\t-m <path> 人脸检测模型 (默认 %s)\n", DEFAULT_MODEL);
	printf("\t-t <thr>  置信度阈值 (默认 %.2f)\n", BOX_THRESH);
	printf("\t-d <dev>  framebuffer 设备 (默认 /dev/fb0)\n");
	printf("\t-a <dir>  IQ 文件目录 (默认 /oem/usr/share/iqfiles)\n");
	printf("\t-w <w>    取流宽 (默认等于屏幕宽)\n");
	printf("\t-h <h>    取流高 (默认等于屏幕高)\n");
	printf("\t-c <chn>  VI 通道号 (默认 1)\n");
	printf("\t-I <id>   摄像头编号 (默认 0)\n");
	printf("\t-?        显示本帮助\n");
}

int main(int argc, char *argv[]) {
	SAMPLE_VI_CTX_S vi;
	fb_display_t *fb = NULL;
	pthread_t tid;
	int thread_started = 0;
	const char *fbdev = "/dev/fb0";
	const char *iq_dir = "/oem/usr/share/iqfiles";
	const char *model_path = DEFAULT_MODEL;
	int cam_w = 0, cam_h = 0;
	int cam_id = 0, vi_chn = 1;
	int cap_frames = 0, fail_logged = 0, drawn_logged = 0;
	uint64_t t_stat;
	int c;

	while ((c = getopt(argc, argv, "m:t:d:a:w:h:c:I:?")) != -1) {
		switch (c) {
		case 'm':
			model_path = optarg;
			break;
		case 't':
			g_box_thresh = (float)atof(optarg);
			break;
		case 'd':
			fbdev = optarg;
			break;
		case 'a':
			iq_dir = optarg;
			break;
		case 'w':
			cam_w = atoi(optarg);
			break;
		case 'h':
			cam_h = atoi(optarg);
			break;
		case 'c':
			vi_chn = atoi(optarg);
			break;
		case 'I':
			cam_id = atoi(optarg);
			break;
		case '?':
		default:
			usage(argv[0]);
			return 0;
		}
	}

	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);
	color_tab_init();
	memset(&vi, 0, sizeof(vi));
	memset(&g_snap, 0, sizeof(g_snap));
	g_snap.latest = -1;

	fb = fb_open(fbdev);
	if (!fb) {
		printf("[det] [错误] 打开 %s 失败\n", fbdev);
		return 1;
	}
	if (cam_w <= 0)
		cam_w = fb_width(fb);
	if (cam_h <= 0)
		cam_h = fb_height(fb);
	printf("[det] 屏幕 %dx%d，取流 %dx%d，模型 %s\n", fb_width(fb), fb_height(fb), cam_w, cam_h,
	       model_path);

	/* 3A 必须运行，否则画面偏暗偏色 */
	if (SAMPLE_COMM_ISP_Init(cam_id, RK_AIQ_WORKING_MODE_NORMAL, RK_FALSE, (RK_CHAR *)iq_dir) !=
	    RK_SUCCESS) {
		printf("[det] [错误] ISP 初始化失败，检查 IQ 目录: %s\n", iq_dir);
		fb_close(fb);
		return 1;
	}
	if (SAMPLE_COMM_ISP_Run(cam_id) != RK_SUCCESS) {
		printf("[det] [错误] ISP Run 失败\n");
		goto out_isp;
	}
	if (RK_MPI_SYS_Init() != RK_SUCCESS) {
		printf("[det] [错误] RK_MPI_SYS_Init 失败\n");
		goto out_isp;
	}

	vi.u32Width = (RK_U32)cam_w;
	vi.u32Height = (RK_U32)cam_h;
	vi.s32DevId = cam_id;
	vi.u32PipeId = cam_id;
	vi.s32ChnId = vi_chn;
	vi.stChnAttr.stIspOpt.u32BufCount = 3;
	vi.stChnAttr.stIspOpt.enMemoryType = VI_V4L2_MEMORY_TYPE_DMABUF;
	vi.stChnAttr.u32Depth = 1;
	vi.stChnAttr.enPixelFormat = RK_FMT_YUV420SP;
	vi.stChnAttr.enCompressMode = COMPRESS_MODE_NONE;
	vi.stChnAttr.stFrameRate.s32SrcFrameRate = -1;
	vi.stChnAttr.stFrameRate.s32DstFrameRate = -1;
	if (SAMPLE_COMM_VI_CreateChn(&vi) != RK_SUCCESS) {
		printf("[det] [错误] 创建 VI 通道失败（检查 -w/-h 是否被 ISP 支持）\n");
		goto out_sys;
	}
	printf("[det] VI 已创建: %dx%d chn %d\n", cam_w, cam_h, vi_chn);

	if (model_init(model_path) != 0)
		goto out_vi;

	t_stat = now_ms();
	printf("[det] 开始运行：置信度阈值 %.2f，画面刷新与推理分离，推理用最近一帧快照，Ctrl+C 退出\n",
	       g_box_thresh);

	while (!g_quit) {
		VIDEO_FRAME_INFO_S frame;
		RK_U8 *base;
		RK_U32 vw, vh;
		RK_S32 r;

		r = RK_MPI_VI_GetChnFrame(vi.u32PipeId, vi.s32ChnId, &frame, 1000);
		if (r != RK_SUCCESS) {
			if (!fail_logged) {
				printf("[det] 取帧失败 0x%x\n", r);
				fail_logged = 1;
			}
			continue;
		}
		fail_logged = 0;

		/* 硬件写完的内存，回读前先失效 cache */
		RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_TRUE);
		base = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(frame.stVFrame.pMbBlk);
		vw = frame.stVFrame.u32VirWidth;
		vh = frame.stVFrame.u32VirHeight;

		if (base && vw && vh) {
			g_cam_w = (int)frame.stVFrame.u32Width;
			g_cam_h = (int)frame.stVFrame.u32Height;

			/* 1. 先刷摄像头画面 */
			fb_show_nv12(fb, g_cam_w, g_cam_h, base, (int)vw, base + (size_t)vw * vh, (int)vw);

			/* 2. 叠加最近一次检测结果 */
			draw_detections(fb);
			if (!drawn_logged && g_det.count > 0) {
				printf("[det] 首次在画面上叠加 %d 个检测框\n", g_det.count);
				drawn_logged = 1;
			}

			/* 3. 推理线程空闲时才发布新快照（自然降到 NPU 能承受的频率） */
			if (!thread_started) {
				if (snapshot_start((int)vw, (int)vh, &tid) == 0)
					thread_started = 1;
			} else if (snapshot_idle()) {
				publish_frame(base);
			}
			cap_frames++;
		}

		RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);

		if (now_ms() - t_stat >= 2000) {
			printf("[det] 取帧/显示 %.1f fps\n", cap_frames * 1000.0 / (double)(now_ms() - t_stat));
			cap_frames = 0;
			t_stat = now_ms();
		}
	}

	/* 优雅退出：先停推理线程，再拆 VI / RKNN / fb */
	g_quit = 1;
	pthread_mutex_lock(&g_snap.lock);
	pthread_cond_broadcast(&g_snap.cond);
	pthread_mutex_unlock(&g_snap.lock);
	if (thread_started)
		pthread_join(tid, NULL);

	model_deinit();
out_vi:
	SAMPLE_COMM_VI_DestroyChn(&vi);
out_sys:
	RK_MPI_SYS_Exit();
out_isp:
	SAMPLE_COMM_ISP_Stop(cam_id);
	fb_close(fb);
	printf("[det] 退出\n");
	return 0;
}



