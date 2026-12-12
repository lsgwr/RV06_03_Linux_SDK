/*
 * rknn_rtsp_detect —— RV1106 摄像头人脸检测 + 把框烧录进视频 + H.265 编码 + RTSP 推流（纯用户态）
 *
 * 链路：
 *   ISP -> VI(SC3336, NV12 800x480) --+--> 取帧线程（本文件主循环）
 *                                     |     1. GetChnFrame 取一帧
 *                                     |     2. 按最近一次检测结果在 NV12 上直接写红色框
 *                                     |     3. SendFrame 送 VENC（用户送帧模式，不 Bind）
 *                                     |     4. 推理线程空闲时拷一份快照给它
 *                                     |
 *                                     +--> 推理线程：NV12 -> 640x640 RGB888 -> RKNN(NPU)
 *                                          -> yolov5 解码 + NMS -> 更新"最新检测框"
 *
 *   编码线程：RK_MPI_VENC_GetStream -> rtsp_tx_video -> RKRTSP(:554 /live/0)
 *
 * 为什么不用 VENC 的 OSD/RGN 而是直接在 YUV 上画：
 *   本 SDK 的 librockit 导出了 RK_MPI_RGN_* 符号，但 RV1106 这条产品线上
 *   OSD/OVERLAY 需要额外的 bitmap 画布与 16 对齐的区域，实测这条路在本板上不可用；
 *   而"VI 取帧 -> CPU 写 YUV -> SendFrame"是 rkipc 自己在 rv1106 上用的量产方案
 *   (rkipc_get_vi_draw_send_venc)，可靠且不占硬件资源，因此本程序采用后者。
 *
 * 运行前需停掉占用摄像头的进程：
 *   killall lvgl_app_v9 cam_fb_player mpi_verify rknn_fb_detect rkipc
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
#include "rtsp_demo.h"
#include "sample_comm.h"

#define DEFAULT_MODEL "/userdata/yolov5n-face-rv1106.rknn"
#define DEFAULT_IQ    "/oem/usr/share/iqfiles"

/* 摄像头 / 编码参数 */
#define VI_DEV_ID    0
#define VI_PIPE_ID   0
#define VI_CHN_ID    1
#define VENC_CHN_ID  0

#define DEF_WIDTH    800
#define DEF_HEIGHT   480
#define VENC_BITRATE_KBPS 2048 /* 约 2Mbps，与 rkipc 默认档一致 */
#define VENC_GOP     30
#define DEF_RTSP_PORT 554
#define DEF_RTSP_PATH "/live/0"

/* yolov5n-face：每个 anchor 属性数 = 4(box) + 1(obj) + 10(5 个关键点) + 1(cls)
 * 输出 48 通道 = 3 anchor x 16，人脸类别分在偏移 15（单类别模型） */
#define PROP_BOX_SIZE 16
#define PROP_CLS_IDX  15
#define NMS_THRESH    0.5f
#define BOX_THRESH    0.5f
#define MAX_FACES     32
#define MAX_CANDS     512
#define BOX_LINE_W    4 /* 框线宽（像素） */

/* NV12 亮红色：BT.601 还原约 RGB(249,44,34) */
#define BOX_Y  76
#define BOX_U  110
#define BOX_V  240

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

static volatile sig_atomic_t g_quit = 0;

static snap_t g_snap;
static volatile int g_snap_done = 0; /* 推理线程已消费的快照数，用于背压 */
static pthread_mutex_t g_det_lock = PTHREAD_MUTEX_INITIALIZER;
static det_list_t g_det;             /* 最近一次检测结果（模型坐标） */

/* 统计量：单核 A7，用 volatile 计数即可，主线程读后清零 */
static volatile int g_enc_frames = 0;   /* 编码线程收到的码流帧数 */
static volatile int g_det_frames = 0;   /* 推理线程完成的推理次数 */
static volatile unsigned long long g_tx_bytes = 0; /* 已推流字节数 */
static volatile double g_det_ms = 0.0;  /* 最近一次"转换 + 推理 + 后处理"耗时 */

/* 摄像头/模型尺寸 */
static int g_cam_w = DEF_WIDTH, g_cam_h = DEF_HEIGHT;
static int g_model_w, g_model_h;
static int g_vir_w, g_vir_h; /* VI 帧实际 stride 尺寸 */
static float g_box_thresh = BOX_THRESH;

/* 首帧标注后 dump 一份 NV12，用于离线确认"框真的烧进画面了" */
static const char *g_dump_path = NULL;
static int g_dumped = 0;      /* 已 dump 过带框帧 */
static int g_plain_dumped = 0; /* 已 dump 过一帧无框画面（排查用） */
static int g_selftest = 0;     /* -s：注入一个固定的自检框，验证烧框链路 */

/* RTSP */
static rtsp_demo_handle g_rtsp_demo = NULL;
static rtsp_session_handle g_rtsp_session = NULL;

/* 固定点 BT.601 色度表（NV12 -> RGB，给 NPU 喂图用） */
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

/* ---------- NV12 上填充矩形（画红框用） ----------
 * ystride：亮/色度平面行字节数；vheight：色度平面相对帧首的偏移行数（= 帧 stride 高度） */
static void fill_rect_nv12(RK_U8 *base, int ystride, int vheight, int fw, int fh, int x, int y,
                           int w, int h) {
	int r, c;

	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > fw)
		w = fw - x;
	if (y + h > fh)
		h = fh - y;
	if (w <= 0 || h <= 0)
		return;

	/* 亮度平面整块写 */
	for (r = y; r < y + h; r++)
		memset(base + (size_t)r * (size_t)ystride + (size_t)x, BOX_Y, (size_t)w);

	/* 色度平面按 2x2 采样，起点/终点向外对齐到偶数 */
	{
		int cx = x & ~1;
		int cy = y & ~1;
		int cw = ((x + w + 1) & ~1) - cx;
		int ch = ((y + h + 1) & ~1) - cy;
		RK_U8 *uv = base + (size_t)ystride * (size_t)vheight;

		if (cx + cw > fw)
			cw = fw - cx;
		if (cy + ch > fh)
			ch = fh - cy;
		for (r = cy; r < cy + ch; r += 2) {
			RK_U8 *row = uv + (size_t)(r >> 1) * (size_t)ystride;
			for (c = cx; c < cx + cw; c += 2) {
				row[c] = BOX_U;
				row[c + 1] = BOX_V;
			}
		}
	}
}

/* 按最近一次检测结果在 NV12 帧上写 4 条红边 = 一个框 */
static int draw_detections(RK_U8 *base, int ystride, int vheight, int fw, int fh) {
	det_list_t d;
	int i, drawn = 0;

	pthread_mutex_lock(&g_det_lock);
	d = g_det;
	pthread_mutex_unlock(&g_det_lock);

	if (g_selftest && d.count < MAX_FACES) {
		/* -s 自检：在模型坐标系里塞一个固定框，后续缩放与绘制路径和真实检测框完全一致 */
		det_t *s = &d.det[d.count++];
		s->x1 = (float)g_model_w * 0.30f;
		s->y1 = (float)g_model_h * 0.22f;
		s->x2 = (float)g_model_w * 0.70f;
		s->y2 = (float)g_model_h * 0.78f;
		s->prob = 1.0f;
	}

	if (d.count <= 0)
		return 0;

	for (i = 0; i < d.count; i++) {
		/* 模型坐标 -> 摄像头坐标 */
		int x1 = (int)(d.det[i].x1 * (float)fw / (float)g_model_w);
		int x2 = (int)(d.det[i].x2 * (float)fw / (float)g_model_w);
		int y1 = (int)(d.det[i].y1 * (float)fh / (float)g_model_h);
		int y2 = (int)(d.det[i].y2 * (float)fh / (float)g_model_h);
		int w, h;

		if (x1 < 0)
			x1 = 0;
		if (y1 < 0)
			y1 = 0;
		if (x2 > fw - 1)
			x2 = fw - 1;
		if (y2 > fh - 1)
			y2 = fh - 1;
		w = x2 - x1 + 1;
		h = y2 - y1 + 1;
		if (w < BOX_LINE_W * 2 || h < BOX_LINE_W * 2)
			continue;

		fill_rect_nv12(base, ystride, vheight, fw, fh, x1, y1, w, BOX_LINE_W); /* 上 */
		fill_rect_nv12(base, ystride, vheight, fw, fh, x1, y2 - BOX_LINE_W + 1, w,
		               BOX_LINE_W); /* 下 */
		fill_rect_nv12(base, ystride, vheight, fw, fh, x1, y1, BOX_LINE_W, h); /* 左 */
		fill_rect_nv12(base, ystride, vheight, fw, fh, x2 - BOX_LINE_W + 1, y1, BOX_LINE_W,
		               h); /* 右 */
		drawn++;
	}
	return drawn;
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

	memset(&g_model, 0, sizeof(g_model));

	fp = fopen(path, "rb");
	if (!fp) {
		printf("[rr] [错误] 打开模型 %s 失败\n", path);
		return -1;
	}
	fseek(fp, 0, SEEK_END);
	size = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	data = malloc((size_t)size);
	if (!data) {
		printf("[rr] [错误] 申请 %ld 字节读模型失败\n", size);
		fclose(fp);
		return -1;
	}
	if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
		printf("[rr] [错误] 读取模型内容失败\n");
		free(data);
		fclose(fp);
		return -1;
	}
	fclose(fp);

	ret = rknn_init(&g_model.ctx, data, (uint32_t)size, 0, NULL);
	free(data);
	if (ret != RKNN_SUCC) {
		printf("[rr] [错误] rknn_init 返回 %d（%s）\n", ret, err_str(ret));
		return -1;
	}

	memset(&ver, 0, sizeof(ver));
	if (rknn_query(g_model.ctx, RKNN_QUERY_SDK_VERSION, &ver, sizeof(ver)) == RKNN_SUCC)
		printf("[rr] RKNN runtime %s / 驱动 %s\n", ver.api_version, ver.drv_version);

	memset(&io_num, 0, sizeof(io_num));
	if (rknn_query(g_model.ctx, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num)) != RKNN_SUCC) {
		printf("[rr] [错误] 查询输入输出数量失败\n");
		goto fail;
	}
	if (io_num.n_output < 3) {
		printf("[rr] [错误] 输出个数 %u 与 yolov5 三层结构不符\n", io_num.n_output);
		goto fail;
	}
	g_model.n_out = 3;

	memset(&g_model.in_attr, 0, sizeof(g_model.in_attr));
	g_model.in_attr.index = 0;
	if (rknn_query(g_model.ctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &g_model.in_attr,
	               sizeof(g_model.in_attr)) != RKNN_SUCC) {
		printf("[rr] [错误] 查询 NATIVE 输入属性失败\n");
		goto fail;
	}
	g_model.in_attr.type = RKNN_TENSOR_UINT8;
	g_model.in_attr.fmt = RKNN_TENSOR_NHWC;
	g_model.in_mem = rknn_create_mem(g_model.ctx, g_model.in_attr.size_with_stride);
	if (!g_model.in_mem) {
		printf("[rr] [错误] 输入 tensor 申请 %u 字节失败\n", g_model.in_attr.size_with_stride);
		goto fail;
	}
	ret = rknn_set_io_mem(g_model.ctx, g_model.in_mem, &g_model.in_attr);
	if (ret != RKNN_SUCC) {
		printf("[rr] [错误] rknn_set_io_mem(输入) 返回 %d（%s）\n", ret, err_str(ret));
		goto fail;
	}

	g_model_w = (int)g_model.in_attr.dims[2];
	g_model_h = (int)g_model.in_attr.dims[1];
	printf("[rr] 模型输入 %dx%dx%d，tensor 字节数 %u\n", g_model_w, g_model_h,
	       (int)g_model.in_attr.dims[3], g_model.in_attr.size_with_stride);

	for (i = 0; i < g_model.n_out; i++) {
		memset(&g_model.out_attr[i], 0, sizeof(g_model.out_attr[i]));
		g_model.out_attr[i].index = i;
		if (rknn_query(g_model.ctx, RKNN_QUERY_NATIVE_NHWC_OUTPUT_ATTR, &g_model.out_attr[i],
		               sizeof(g_model.out_attr[i])) != RKNN_SUCC) {
			printf("[rr] [错误] 查询输出 %d 属性失败\n", i);
			goto fail;
		}
		g_model.out_mem[i] = rknn_create_mem(g_model.ctx, g_model.out_attr[i].size_with_stride);
		if (!g_model.out_mem[i]) {
			printf("[rr] [错误] 输出 %d 申请 %u 字节失败\n", i,
			       g_model.out_attr[i].size_with_stride);
			goto fail;
		}
		ret = rknn_set_io_mem(g_model.ctx, g_model.out_mem[i], &g_model.out_attr[i]);
		if (ret != RKNN_SUCC) {
			printf("[rr] [错误] rknn_set_io_mem(输出 %d) 返回 %d（%s）\n", i, ret, err_str(ret));
			goto fail;
		}
		printf("[rr] 输出[%d] %ux%u 通道 %u，zp=%d scale=%f\n", i, g_model.out_attr[i].dims[1],
		       g_model.out_attr[i].dims[2], g_model.out_attr[i].dims[3], g_model.out_attr[i].zp,
		       g_model.out_attr[i].scale);
	}

	printf("[rr] RKNN 零拷贝内存就绪，模型 %s 加载完成\n", path);
	return 0;

fail:
	for (i = 0; i < g_model.n_out; i++) {
		if (g_model.out_mem[i])
			rknn_destroy_mem(g_model.ctx, g_model.out_mem[i]);
	}
	if (g_model.in_mem)
		rknn_destroy_mem(g_model.ctx, g_model.in_mem);
	rknn_destroy(g_model.ctx);
	memset(&g_model, 0, sizeof(g_model));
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
	memset(&g_model, 0, sizeof(g_model));
}

/* ---------- 后处理：yolov5 解码 + NMS（算法/阈值/anchors 沿用 rknn_fb_detect） ---------- */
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
		int stride_x = gw > 0 ? g_model_w / gw : 0;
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
			float x1, y1, x2, y2, inter, area_i, area_j, uni;

			if (!(cand[j].prob > 0.0f))
				continue;
			x1 = fmaxf(cand[i].x1, cand[j].x1);
			y1 = fmaxf(cand[i].y1, cand[j].y1);
			x2 = fminf(cand[i].x2, cand[j].x2);
			y2 = fminf(cand[i].y2, cand[j].y2);
			inter = fmaxf(0.0f, x2 - x1) * fmaxf(0.0f, y2 - y1);
			area_i = (cand[i].x2 - cand[i].x1) * (cand[i].y2 - cand[i].y1);
			area_j = (cand[j].x2 - cand[j].x1) * (cand[j].y2 - cand[j].y1);
			uni = area_i + area_j - inter;
			if (uni > 0.0f && inter / uni > NMS_THRESH) {
				keep = 0;
				break;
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

static int snapshot_idle(void) {
	int idle;
	pthread_mutex_lock(&g_snap.lock);
	idle = (g_snap.seq == (uint64_t)g_snap_done);
	pthread_mutex_unlock(&g_snap.lock);
	return idle;
}

/* ---------- 推理线程：等新快照 -> 转换 -> NPU 推理 -> 后处理 ---------- */
static void *infer_thread(void *arg) {
	uint8_t *local;
	uint64_t seen = 0;

	(void)arg;
	local = (uint8_t *)malloc(g_snap.bytes);
	if (!local) {
		printf("[rr] [错误] 推理线程申请 %zu 字节失败\n", g_snap.bytes);
		return NULL;
	}

	printf("[rr] 推理线程启动（快照 %dx%d，模型输入 %dx%d，RGB 行字节 %d）\n", g_vir_w, g_vir_h,
	       g_model_w, g_model_h, g_conv.row_stride);

	while (!g_quit) {
		int slot;
		double t0;
		det_list_t r;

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
			printf("[rr] [错误] rknn_run 失败\n");
			continue;
		}
		memset(&r, 0, sizeof(r));
		post_process(&r);
		g_det_ms = now_ms_f() - t0;

		pthread_mutex_lock(&g_det_lock);
		g_det = r;
		pthread_mutex_unlock(&g_det_lock);

		g_det_frames++;
	}

	free(local);
	return NULL;
}

/* ---------- 编码线程：GetStream -> rtsp_tx_video ---------- */
static void *encode_thread(void *arg) {
	VENC_STREAM_S stream;
	RK_S32 ret;

	(void)arg;
	memset(&stream, 0, sizeof(stream));
	/* 码流可能存在多个 pack，多留空间避免越界写坏堆 */
	stream.pstPack = (VENC_PACK_S *)malloc(sizeof(VENC_PACK_S) * 16);
	if (!stream.pstPack) {
		printf("[rr] [错误] 分配码流 pack 结构失败\n");
		return NULL;
	}
	printf("[rr] 编码线程启动（GetStream -> rtsp_tx_video）\n");

	while (!g_quit) {
		RK_U32 i, total = 0;

		ret = RK_MPI_VENC_GetStream(VENC_CHN_ID, &stream, 1000);
		if (ret != RK_SUCCESS) {
			usleep(10 * 1000);
			continue;
		}

		for (i = 0; i < stream.u32PackCount && i < 16; i++) {
			VENC_PACK_S *pack = &stream.pstPack[i];
			RK_U8 *data = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(pack->pMbBlk);

			if (!data || pack->u32Len == 0)
				continue;
			if (g_rtsp_session)
				rtsp_tx_video(g_rtsp_session, data, (int)pack->u32Len, pack->u64PTS);
			total += pack->u32Len;
		}

		if (g_rtsp_demo)
			rtsp_do_event(g_rtsp_demo);

		if (total) {
			g_enc_frames++;
			g_tx_bytes += total;
		}
		RK_MPI_VENC_ReleaseStream(VENC_CHN_ID, &stream);
	}

	free(stream.pstPack);
	return NULL;
}

/* ---------- 各模块初始化，失败返回 -1 ---------- */
static int vi_init(int cam_id, int vi_chn, int w, int h, SAMPLE_VI_CTX_S *vi) {
	RK_S32 ret;

	memset(vi, 0, sizeof(*vi));
	vi->u32Width = (RK_U32)w;
	vi->u32Height = (RK_U32)h;
	vi->s32DevId = cam_id;
	vi->u32PipeId = cam_id;
	vi->s32ChnId = vi_chn;
	vi->stChnAttr.stIspOpt.u32BufCount = 3;
	vi->stChnAttr.stIspOpt.enMemoryType = VI_V4L2_MEMORY_TYPE_DMABUF;
	vi->stChnAttr.u32Depth = 2; /* 允许用户态 GetChnFrame */
	vi->stChnAttr.enPixelFormat = RK_FMT_YUV420SP;
	vi->stChnAttr.enCompressMode = COMPRESS_MODE_NONE;
	vi->stChnAttr.stFrameRate.s32SrcFrameRate = -1;
	vi->stChnAttr.stFrameRate.s32DstFrameRate = -1;

	ret = SAMPLE_COMM_VI_CreateChn(vi);
	if (ret != RK_SUCCESS) {
		printf("[rr] [错误] SAMPLE_COMM_VI_CreateChn 失败 返回 0x%x（dev %d pipe %d chn %d）\n", ret,
		       cam_id, cam_id, vi_chn);
		return -1;
	}
	printf("[rr] VI 创建成功: dev %d pipe %d chn %d, %dx%d NV12, 返回 0x%x\n", cam_id, cam_id,
	       vi_chn, w, h, ret);
	return 0;
}

/* 用户送帧模式的 VENC：不 Bind VPSS，由程序自己 SendFrame */
static int venc_init(int w, int h) {
	VENC_CHN_ATTR_S chn_attr;
	VENC_RECV_PIC_PARAM_S recv_param;
	RK_S32 ret;

	memset(&chn_attr, 0, sizeof(chn_attr));
	chn_attr.stVencAttr.enType = RK_VIDEO_ID_HEVC;
	chn_attr.stVencAttr.enPixelFormat = RK_FMT_YUV420SP;
	chn_attr.stVencAttr.enMirror = MIRROR_NONE;
	chn_attr.stVencAttr.u32PicWidth = (RK_U32)w;
	chn_attr.stVencAttr.u32PicHeight = (RK_U32)h;
	chn_attr.stVencAttr.u32VirWidth = (RK_U32)((w + 15) & ~15);
	chn_attr.stVencAttr.u32VirHeight = (RK_U32)((h + 15) & ~15);
	chn_attr.stVencAttr.u32StreamBufCnt = 3;
	chn_attr.stVencAttr.u32BufSize = (RK_U32)(w * h * 3 / 2);

	chn_attr.stRcAttr.enRcMode = VENC_RC_MODE_H265CBR;
	chn_attr.stRcAttr.stH265Cbr.u32Gop = VENC_GOP;
	chn_attr.stRcAttr.stH265Cbr.u32BitRate = VENC_BITRATE_KBPS;
	chn_attr.stRcAttr.stH265Cbr.u32SrcFrameRateNum = 30;
	chn_attr.stRcAttr.stH265Cbr.u32SrcFrameRateDen = 1;
	chn_attr.stRcAttr.stH265Cbr.fr32DstFrameRateNum = 30;
	chn_attr.stRcAttr.stH265Cbr.fr32DstFrameRateDen = 1;
	chn_attr.stRcAttr.stH265Cbr.u32StatTime = 1;

	chn_attr.stGopAttr.enGopMode = VENC_GOPMODE_NORMALP;
	chn_attr.stGopAttr.u32MaxLtrCount = 1;

	ret = RK_MPI_VENC_CreateChn(VENC_CHN_ID, &chn_attr);
	if (ret != RK_SUCCESS) {
		printf("[rr] [错误] RK_MPI_VENC_CreateChn(chn %d) 失败 返回 0x%x\n", VENC_CHN_ID, ret);
		return -1;
	}
	printf("[rr] VENC CreateChn 成功: chn %d H265 CBR %dKbps GOP %d, %dx%d, 返回 0x%x\n",
	       VENC_CHN_ID, VENC_BITRATE_KBPS, VENC_GOP, w, h, ret);

	memset(&recv_param, 0, sizeof(recv_param));
	recv_param.s32RecvPicNum = -1;
	ret = RK_MPI_VENC_StartRecvFrame(VENC_CHN_ID, &recv_param);
	if (ret != RK_SUCCESS) {
		printf("[rr] [错误] RK_MPI_VENC_StartRecvFrame(chn %d) 失败 返回 0x%x\n", VENC_CHN_ID, ret);
		return -1;
	}
	printf("[rr] VENC StartRecvFrame 成功（用户送帧模式），返回 0x%x\n", ret);
	return 0;
}

static int rtsp_init(int port, const char *path) {
	g_rtsp_demo = create_rtsp_demo(port);
	if (!g_rtsp_demo) {
		printf("[rr] [错误] create_rtsp_demo(%d) 返回空，端口可能被占用\n", port);
		return -1;
	}
	g_rtsp_session = rtsp_new_session(g_rtsp_demo, path);
	if (!g_rtsp_session) {
		printf("[rr] [错误] rtsp_new_session(%s) 返回空\n", path);
		return -1;
	}
	/* 编码类型必须与 VENC 一致：H265 就传 H265 */
	if (rtsp_set_video(g_rtsp_session, RTSP_CODEC_ID_VIDEO_H265, NULL, 0) != 0) {
		printf("[rr] [错误] rtsp_set_video(RTSP_CODEC_ID_VIDEO_H265) 失败\n");
		return -1;
	}
	rtsp_sync_video_ts(g_rtsp_session, rtsp_get_reltime(), rtsp_get_ntptime());
	printf("[rr] RKRTSP 服务已启动: rtsp://<板卡IP>:%d%s (H265)\n", port, path);
	return 0;
}

/* 首帧带框的 NV12 落盘，便于离线确认框已烧进视频 */
static void dump_frame(const char *tag, const char *path, const uint8_t *base, int stride,
                       int vheight) {
	size_t bytes = (size_t)stride * (size_t)vheight * 3 / 2;
	FILE *fp = fopen(path, "wb");

	if (!fp) {
		printf("[rr] [警告] 打开 dump 文件 %s 失败\n", path);
		return;
	}
	if (fwrite(base, 1, bytes, fp) != bytes)
		printf("[rr] [警告] 写 dump 文件不完整\n");
	fclose(fp);
	printf("[rr] 已 dump %s 的 NV12 帧到 %s（stride %d，高 %d，%zu 字节）\n", tag, path, stride,
	       vheight, bytes);
}

int main(int argc, char *argv[]) {
	SAMPLE_VI_CTX_S vi;
	pthread_t enc_tid, inf_tid;
	int have_enc = 0, have_inf = 0;
	int stage = 0;
	int cam_w = DEF_WIDTH, cam_h = DEF_HEIGHT;
	int cam_id = VI_DEV_ID, vi_chn = VI_CHN_ID;
	int rtsp_port = DEF_RTSP_PORT;
	const char *rtsp_path = DEF_RTSP_PATH;
	const char *model_path = DEFAULT_MODEL;
	const char *iq_dir = DEFAULT_IQ;
	int cap_frames = 0, draw_logged = 0, get_fail = 0, send_fail = 0;
	uint64_t t_stat;
	int c;

	while ((c = getopt(argc, argv, "m:t:p:u:w:h:I:c:a:o:s?")) != -1) {
		switch (c) {
		case 'm':
			model_path = optarg;
			break;
		case 't':
			g_box_thresh = (float)atof(optarg);
			break;
		case 'p':
			rtsp_port = atoi(optarg);
			break;
		case 'u':
			rtsp_path = optarg;
			break;
		case 'w':
			cam_w = atoi(optarg);
			break;
		case 'h':
			cam_h = atoi(optarg);
			break;
		case 'I':
			cam_id = atoi(optarg);
			break;
		case 'c':
			vi_chn = atoi(optarg);
			break;
		case 'a':
			iq_dir = optarg;
			break;
		case 'o':
			g_dump_path = optarg;
			break;
		case 's':
			g_selftest = 1;
			break;
		case '?':
		default:
			printf("用法: %s [选项]\n", argv[0]);
			printf("\t-m <path> 人脸检测模型 (默认 %s)\n", DEFAULT_MODEL);
			printf("\t-t <thr>  置信度阈值 (默认 %.2f)\n", BOX_THRESH);
			printf("\t-p <port> RTSP 端口 (默认 %d)\n", DEF_RTSP_PORT);
			printf("\t-u <path> RTSP 路径 (默认 %s)\n", DEF_RTSP_PATH);
			printf("\t-w <w>    取流宽 (默认 %d)\n", DEF_WIDTH);
			printf("\t-h <h>    取流高 (默认 %d)\n", DEF_HEIGHT);
			printf("\t-I <id>   摄像头编号 (默认 %d)\n", VI_DEV_ID);
			printf("\t-c <chn>  VI 通道号 (默认 %d)\n", VI_CHN_ID);
			printf("\t-a <dir>  IQ 文件目录 (默认 %s)\n", DEFAULT_IQ);
			printf("\t-o <path> 首次画框后 dump 一帧 NV12 到该文件（可选）\n");
			printf("\t-s        自检：额外画一个固定框，用于验证烧框链路（可选）\n");
			printf("\t-?        显示本帮助\n");
			return (c == '?') ? 0 : 1;
		}
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);
	/* rtsp_demo 向已断开的客户端写数据时会产生 SIGPIPE，必须忽略 */
	signal(SIGPIPE, SIG_IGN);
	color_tab_init();
	memset(&g_snap, 0, sizeof(g_snap));
	g_snap.latest = -1;

	printf("[rr] ==== 人脸检测 + 画面烧框 + H.265 编码 + RTSP 推流 ====\n");
	printf("[rr] 取流 %dx%d，模型 %s，阈值 %.2f，RTSP 端口 %d 路径 %s\n", cam_w, cam_h, model_path,
	       g_box_thresh, rtsp_port, rtsp_path);

	/* 1. ISP 必须最先起来，否则画面偏暗偏色 */
	if (SAMPLE_COMM_ISP_Init(cam_id, RK_AIQ_WORKING_MODE_NORMAL, RK_FALSE, (RK_CHAR *)iq_dir) !=
	    RK_SUCCESS) {
		printf("[rr] [错误] SAMPLE_COMM_ISP_Init 失败，检查 IQ 目录 %s\n", iq_dir);
		return 1;
	}
	if (SAMPLE_COMM_ISP_Run(cam_id) != RK_SUCCESS) {
		printf("[rr] [错误] SAMPLE_COMM_ISP_Run 失败\n");
		SAMPLE_COMM_ISP_Stop(cam_id);
		return 1;
	}
	printf("[rr] ISP 初始化并启动成功\n");

	/* 2. MPI 系统 */
	if (RK_MPI_SYS_Init() != RK_SUCCESS) {
		printf("[rr] [错误] RK_MPI_SYS_Init 失败\n");
		goto out_isp;
	}
	stage = 2;

	/* 3. VI 通道（只到 VI，不建 VPSS：帧由程序取出、画框后自己送 VENC） */
	if (vi_init(cam_id, vi_chn, cam_w, cam_h, &vi) < 0)
		goto out;
	stage = 3;

	/* 4. NPU 模型 */
	if (model_init(model_path) < 0)
		goto out;
	stage = 4;

	/* 5. 编码通道（用户送帧） */
	if (venc_init(cam_w, cam_h) < 0)
		goto out;
	stage = 5;

	/* 6. RTSP 服务 */
	if (rtsp_init(rtsp_port, rtsp_path) < 0)
		goto out;
	stage = 6;

	/* 7. 编码线程 */
	if (pthread_create(&enc_tid, NULL, encode_thread, NULL) != 0) {
		printf("[rr] [错误] 创建编码线程失败\n");
		goto out;
	}
	have_enc = 1;

	/* 8. 取帧线程（主循环）：取帧 -> 画框 -> 送编码，首帧到达后再起推理线程 */
	printf("[rr] 开始运行，Ctrl+C 退出\n");
	t_stat = now_ms();
	while (!g_quit) {
		VIDEO_FRAME_INFO_S frame;
		RK_U8 *base;
		RK_U32 vw, vh, w, h;
		RK_S32 ret;
		int drawn;

		memset(&frame, 0, sizeof(frame));
		ret = RK_MPI_VI_GetChnFrame(vi.u32PipeId, vi.s32ChnId, &frame, 1000);
		if (ret != RK_SUCCESS) {
			if (get_fail++ < 3)
				printf("[rr] [警告] RK_MPI_VI_GetChnFrame 返回 0x%x\n", ret);
			continue;
		}
		get_fail = 0;

		/* 硬件写过的内存，回读前先失效 cache */
		RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_TRUE);
		base = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(frame.stVFrame.pMbBlk);
		w = frame.stVFrame.u32Width;
		h = frame.stVFrame.u32Height;
		vw = frame.stVFrame.u32VirWidth ? frame.stVFrame.u32VirWidth : w;
		vh = frame.stVFrame.u32VirHeight ? frame.stVFrame.u32VirHeight : h;
		if (!base || w == 0 || h == 0) {
			RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);
			continue;
		}
		g_cam_w = (int)w;
		g_cam_h = (int)h;

		/* 推理线程首次拿到帧后按真实 stride 建快照并启动 */
		if (!have_inf) {
			size_t bytes = (size_t)vw * (size_t)vh * 3 / 2;
			int i;

			g_vir_w = (int)vw;
			g_vir_h = (int)vh;
			g_snap.slot[0] = (uint8_t *)malloc(bytes);
			g_snap.slot[1] = (uint8_t *)malloc(bytes);
			g_snap.bytes = bytes;
			g_snap.latest = -1;
			g_snap.write_slot = 0;
			g_snap.seq = 0;
			pthread_mutex_init(&g_snap.lock, NULL);
			pthread_cond_init(&g_snap.cond, NULL);

			g_conv.in_w = g_model_w;
			g_conv.in_h = g_model_h;
			g_conv.dst = (uint8_t *)g_model.in_mem->virt_addr;
			g_conv.row_stride = g_model_w * 3;
			if (g_model.in_attr.size_with_stride > (uint32_t)(g_model_w * g_model_h * 3) &&
			    g_model.in_attr.size_with_stride % (uint32_t)g_model_h == 0)
				g_conv.row_stride = (int)(g_model.in_attr.size_with_stride /
				                          (uint32_t)g_model_h);
			g_conv.xmap = (int *)malloc(sizeof(int) * (size_t)g_model_w);
			g_conv.ymap = (int *)malloc(sizeof(int) * (size_t)g_model_h);
			if (!g_snap.slot[0] || !g_snap.slot[1] || !g_conv.xmap || !g_conv.ymap) {
				printf("[rr] [错误] 申请快照/映射表内存失败\n");
				RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);
				break;
			}
			for (i = 0; i < g_model_w; i++)
				g_conv.xmap[i] = i * g_cam_w / g_model_w;
			for (i = 0; i < g_model_h; i++)
				g_conv.ymap[i] = i * g_cam_h / g_model_h;

			if (pthread_create(&inf_tid, NULL, infer_thread, NULL) != 0) {
				printf("[rr] [错误] 创建推理线程失败\n");
				RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);
				break;
			}
			have_inf = 1;
		}

		/* 把最近一次检测结果烧进这一帧（画在 VI 的 NV12 buffer 上） */
		drawn = draw_detections(base, (int)vw, (int)vh, (int)w, (int)h);
		if (drawn > 0 && !draw_logged) {
			printf("[rr] 首帧烧录 %d 个检测框到画面（NV12 Y=%d U=%d V=%d 亮红）\n", drawn, BOX_Y,
			       BOX_U, BOX_V);
			draw_logged = 1;
		}
		if (g_dump_path && !g_dumped) {
			if (drawn > 0) {
				dump_frame("标注后", g_dump_path, base, (int)vw, (int)vh);
				g_dumped = 1;
			} else if (cap_frames == 30 && !g_plain_dumped) {
				/* 长时间没有检测框时也落一帧，方便确认取流画面是否正常 */
				printf("[rr] 尚未检测到人脸，dump 一帧未标注画面用于排查\n");
				dump_frame("未标注", g_dump_path, base, (int)vw, (int)vh);
				g_plain_dumped = 1;
			}
		}

		/* CPU 改过 buffer，送编码器前必须回写 cache */
		RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_FALSE);

		ret = RK_MPI_VENC_SendFrame(VENC_CHN_ID, &frame, 1000);
		if (ret != RK_SUCCESS) {
			if (send_fail++ < 3)
				printf("[rr] [警告] RK_MPI_VENC_SendFrame 返回 0x%x\n", ret);
		}
		RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);
		cap_frames++;

		/* 推理线程空闲时才发布新快照（自然降到 NPU 能承受的频率，约 6~7fps） */
		if (snapshot_idle())
			publish_frame(base);

		if (now_ms() - t_stat >= 2000) {
			uint64_t elapsed = now_ms() - t_stat;
			det_list_t d;
			int i;

			pthread_mutex_lock(&g_det_lock);
			d = g_det;
			pthread_mutex_unlock(&g_det_lock);
			printf("[rr] 统计: 编码 %.1f fps | 取帧 %.1f fps | 检测 %.1f fps (%.1f ms) | 推流 %llu 字节 | 框 %d 个\n",
			       g_enc_frames * 1000.0 / (double)elapsed,
			       cap_frames * 1000.0 / (double)elapsed,
			       g_det_frames * 1000.0 / (double)elapsed, (double)g_det_ms,
			       (unsigned long long)g_tx_bytes, d.count);
			for (i = 0; i < d.count && i < 4; i++)
				printf("[rr]   框[%d] 置信度 %.2f 画面坐标 (%d,%d)-(%d,%d)\n", i,
				       d.det[i].prob, (int)(d.det[i].x1 * g_cam_w / g_model_w),
				       (int)(d.det[i].y1 * g_cam_h / g_model_h),
				       (int)(d.det[i].x2 * g_cam_w / g_model_w),
				       (int)(d.det[i].y2 * g_cam_h / g_model_h));
			g_enc_frames = 0;
			g_det_frames = 0;
			g_tx_bytes = 0;
			cap_frames = 0;
			t_stat = now_ms();
		}
	}

	printf("[rr] 收到退出信号，开始清理\n");
	g_quit = 1;
	pthread_mutex_lock(&g_snap.lock);
	pthread_cond_broadcast(&g_snap.cond);
	pthread_mutex_unlock(&g_snap.lock);
	if (have_inf)
		pthread_join(inf_tid, NULL);
	if (have_enc)
		pthread_join(enc_tid, NULL);

out:
	if (stage >= 6 && g_rtsp_demo) {
		rtsp_del_demo(g_rtsp_demo);
		printf("[rr] rtsp_del_demo 已调用\n");
		g_rtsp_demo = NULL;
		g_rtsp_session = NULL;
	}
	if (stage >= 5) {
		RK_S32 r = RK_MPI_VENC_StopRecvFrame(VENC_CHN_ID);
		printf("[rr] RK_MPI_VENC_StopRecvFrame 返回 0x%x\n", r);
		r = RK_MPI_VENC_DestroyChn(VENC_CHN_ID);
		printf("[rr] RK_MPI_VENC_DestroyChn 返回 0x%x\n", r);
	}
	if (stage >= 4)
		model_deinit();
	if (stage >= 3) {
		SAMPLE_COMM_VI_DestroyChn(&vi);
		printf("[rr] VI 通道已销毁\n");
	}
	if (stage >= 2) {
		RK_S32 r = RK_MPI_SYS_Exit();
		printf("[rr] RK_MPI_SYS_Exit 返回 0x%x\n", r);
	}
out_isp:
	SAMPLE_COMM_ISP_Stop(cam_id);
	printf("[rr] 退出完成\n");
	return 0;
}
