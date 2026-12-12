/*
 * mpi_verify —— 验证 Luckfox RV1106 RKMPI wiki 文档里的软件链路（纯用户态）
 *
 * 文档声称的链路：
 *   ISP 初始化 -> VI 捕获 -> VPSS 缩放/转格式 -> VENC 硬编 -> RKRTSP 推流
 * 文档声称可用的取帧/取流 API：
 *   RK_MPI_VPSS_GetChnFrame + RK_MPI_MB_Handle2VirAddr 取帧
 *   RK_MPI_VENC_GetStream 取码流
 *
 * 本程序按上述链路实际跑通，并额外起一个线程只取 10 帧验证 VPSS 取帧 API。
 * 运行前需停掉占用摄像头的进程：killall cam_fb_player; killall lvgl_app_v9
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rtsp_demo.h"
#include "sample_comm.h"

/* 采集/编码参数：与 cam_fb_player 可用配置保持一致 */
#define VI_DEV_ID       0
#define VI_PIPE_ID      0
#define VI_CHN_ID       1
#define VPSS_GRP_ID     0
#define VPSS_CHN_ID     0
#define VENC_CHN_ID     0

#define IMG_WIDTH       800
#define IMG_HEIGHT      480
#define VENC_BITRATE_KBPS  2048   /* 约 2Mbps */
#define VENC_GOP        30
#define RTSP_PORT       554
#define RTSP_PATH       "/live/0"

#define IQ_FILE_DIR     "/oem/usr/share/iqfiles"

static volatile int g_quit = 0;
static rtsp_demo_handle g_rtsp_demo = NULL;
static rtsp_session_handle g_rtsp_session = NULL;

/* VI / VPSS / VENC 在 RK_MPI_SYS_Bind 时使用的通道结构 */
static MPP_CHN_S g_vi_chn;
static MPP_CHN_S g_vpss_chn;
static MPP_CHN_S g_venc_chn;

static void sig_handler(int sig) {
	(void)sig;
	g_quit = 1;
}

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *fmt_name(PIXEL_FORMAT_E fmt) {
	switch (fmt) {
	case RK_FMT_YUV420SP:
		return "RK_FMT_YUV420SP(NV12)";
	case RK_FMT_RGB888:
		return "RK_FMT_RGB888";
	case RK_FMT_BGRA8888:
		return "RK_FMT_BGRA8888";
	default:
		return "其他格式";
	}
}

/* ---------- 各模块初始化，失败返回 -1 并打印明确错误码 ---------- */

static int vi_init(void) {
	SAMPLE_VI_CTX_S vi;
	RK_S32 ret;

	memset(&vi, 0, sizeof(vi));
	vi.u32Width = IMG_WIDTH;
	vi.u32Height = IMG_HEIGHT;
	vi.s32DevId = VI_DEV_ID;
	vi.u32PipeId = VI_PIPE_ID;
	vi.s32ChnId = VI_CHN_ID;
	vi.stChnAttr.stIspOpt.u32BufCount = 3;
	vi.stChnAttr.stIspOpt.enMemoryType = VI_V4L2_MEMORY_TYPE_DMABUF;
	/* 绑定时 u32Depth 必须小于 u32BufCount，否则取不到帧 */
	vi.stChnAttr.u32Depth = 1;
	vi.stChnAttr.enPixelFormat = RK_FMT_YUV420SP;
	vi.stChnAttr.enCompressMode = COMPRESS_MODE_NONE;
	vi.stChnAttr.stFrameRate.s32SrcFrameRate = -1;
	vi.stChnAttr.stFrameRate.s32DstFrameRate = -1;

	ret = SAMPLE_COMM_VI_CreateChn(&vi);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] SAMPLE_COMM_VI_CreateChn 失败 返回 0x%x（dev %d pipe %d chn %d）\n",
		       ret, VI_DEV_ID, VI_PIPE_ID, VI_CHN_ID);
		return -1;
	}
	printf("[mpi] VI 创建成功: dev %d pipe %d chn %d, %dx%d %s, 返回 0x%x\n", VI_DEV_ID,
	       VI_PIPE_ID, VI_CHN_ID, IMG_WIDTH, IMG_HEIGHT, fmt_name(RK_FMT_YUV420SP), ret);
	return 0;
}

static int vpss_init(void) {
	VPSS_GRP_ATTR_S grp_attr;
	VPSS_CHN_ATTR_S chn_attr;
	RK_S32 ret;

	memset(&grp_attr, 0, sizeof(grp_attr));
	grp_attr.u32MaxW = IMG_WIDTH;
	grp_attr.u32MaxH = IMG_HEIGHT;
	grp_attr.enPixelFormat = RK_FMT_YUV420SP;
	grp_attr.enDynamicRange = DYNAMIC_RANGE_SDR8;
	grp_attr.enCompressMode = COMPRESS_MODE_NONE;
	grp_attr.stFrameRate.s32SrcFrameRate = -1;
	grp_attr.stFrameRate.s32DstFrameRate = -1;

	ret = RK_MPI_VPSS_CreateGrp(VPSS_GRP_ID, &grp_attr);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VPSS_CreateGrp(grp %d) 失败 返回 0x%x\n", VPSS_GRP_ID, ret);
		return -1;
	}
	printf("[mpi] VPSS CreateGrp 成功: grp %d, %dx%d, 返回 0x%x\n", VPSS_GRP_ID, IMG_WIDTH,
	       IMG_HEIGHT, ret);

	/* 缩放/转格式交给 RGA 硬件 */
	ret = RK_MPI_VPSS_SetVProcDev(VPSS_GRP_ID, VIDEO_PROC_DEV_RGA);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VPSS_SetVProcDev(VIDEO_PROC_DEV_RGA) 失败 返回 0x%x\n", ret);
		return -1;
	}
	printf("[mpi] VPSS SetVProcDev = VIDEO_PROC_DEV_RGA 成功, 返回 0x%x\n", ret);

	memset(&chn_attr, 0, sizeof(chn_attr));
	chn_attr.enChnMode = VPSS_CHN_MODE_USER;
	chn_attr.u32Width = IMG_WIDTH;
	chn_attr.u32Height = IMG_HEIGHT;
	chn_attr.enVideoFormat = VIDEO_FORMAT_LINEAR;
	chn_attr.enPixelFormat = RK_FMT_YUV420SP;
	chn_attr.enDynamicRange = DYNAMIC_RANGE_SDR8;
	chn_attr.enCompressMode = COMPRESS_MODE_NONE;
	chn_attr.u32Depth = 2; /* 允许用户态 GetChnFrame */
	chn_attr.u32FrameBufCnt = 3;
	chn_attr.stFrameRate.s32SrcFrameRate = -1;
	chn_attr.stFrameRate.s32DstFrameRate = -1;

	ret = RK_MPI_VPSS_SetChnAttr(VPSS_GRP_ID, VPSS_CHN_ID, &chn_attr);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VPSS_SetChnAttr(grp %d chn %d) 失败 返回 0x%x\n",
		       VPSS_GRP_ID, VPSS_CHN_ID, ret);
		return -1;
	}
	ret = RK_MPI_VPSS_EnableChn(VPSS_GRP_ID, VPSS_CHN_ID);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VPSS_EnableChn(grp %d chn %d) 失败 返回 0x%x\n",
		       VPSS_GRP_ID, VPSS_CHN_ID, ret);
		return -1;
	}
	printf("[mpi] VPSS 通道配置成功: chn %d 输出 %dx%d %s, 返回 0x%x\n", VPSS_CHN_ID, IMG_WIDTH,
	       IMG_HEIGHT, fmt_name(RK_FMT_YUV420SP), ret);

	ret = RK_MPI_VPSS_StartGrp(VPSS_GRP_ID);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VPSS_StartGrp(grp %d) 失败 返回 0x%x\n", VPSS_GRP_ID, ret);
		return -1;
	}
	printf("[mpi] VPSS StartGrp 成功, 返回 0x%x\n", ret);
	return 0;
}

static int venc_init(void) {
	VENC_CHN_ATTR_S chn_attr;
	VENC_RECV_PIC_PARAM_S recv_param;
	RK_S32 ret;

	memset(&chn_attr, 0, sizeof(chn_attr));
	chn_attr.stVencAttr.enType = RK_VIDEO_ID_HEVC;
	chn_attr.stVencAttr.enPixelFormat = RK_FMT_YUV420SP;
	chn_attr.stVencAttr.enMirror = MIRROR_NONE;
	chn_attr.stVencAttr.u32PicWidth = IMG_WIDTH;
	chn_attr.stVencAttr.u32PicHeight = IMG_HEIGHT;
	chn_attr.stVencAttr.u32VirWidth = IMG_WIDTH;
	chn_attr.stVencAttr.u32VirHeight = IMG_HEIGHT;
	chn_attr.stVencAttr.u32StreamBufCnt = 2;
	chn_attr.stVencAttr.u32BufSize = IMG_WIDTH * IMG_HEIGHT * 3 / 2;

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
		printf("[mpi] [错误] RK_MPI_VENC_CreateChn(chn %d) 失败 返回 0x%x\n", VENC_CHN_ID, ret);
		return -1;
	}
	printf("[mpi] VENC CreateChn 成功: chn %d H265 CBR %dKbps GOP %d, %dx%d, 返回 0x%x\n",
	       VENC_CHN_ID, VENC_BITRATE_KBPS, VENC_GOP, IMG_WIDTH, IMG_HEIGHT, ret);

	recv_param.s32RecvPicNum = -1;
	ret = RK_MPI_VENC_StartRecvFrame(VENC_CHN_ID, &recv_param);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_VENC_StartRecvFrame(chn %d) 失败 返回 0x%x\n", VENC_CHN_ID,
		       ret);
		return -1;
	}
	printf("[mpi] VENC StartRecvFrame 成功, 返回 0x%x\n", ret);
	return 0;
}

static int bind_chn(void) {
	RK_S32 ret;

	memset(&g_vi_chn, 0, sizeof(g_vi_chn));
	g_vi_chn.enModId = RK_ID_VI;
	g_vi_chn.s32DevId = VI_DEV_ID;
	g_vi_chn.s32ChnId = VI_CHN_ID;

	memset(&g_vpss_chn, 0, sizeof(g_vpss_chn));
	g_vpss_chn.enModId = RK_ID_VPSS;
	g_vpss_chn.s32DevId = VPSS_GRP_ID;
	g_vpss_chn.s32ChnId = VPSS_CHN_ID;

	memset(&g_venc_chn, 0, sizeof(g_venc_chn));
	g_venc_chn.enModId = RK_ID_VENC;
	g_venc_chn.s32DevId = 0;
	g_venc_chn.s32ChnId = VENC_CHN_ID;

	ret = RK_MPI_SYS_Bind(&g_vi_chn, &g_vpss_chn);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_SYS_Bind(VI -> VPSS) 失败 返回 0x%x\n", ret);
		return -1;
	}
	printf("[mpi] RK_MPI_SYS_Bind VI(%d,%d) -> VPSS(%d,%d) 成功, 返回 0x%x\n", g_vi_chn.s32DevId,
	       g_vi_chn.s32ChnId, g_vpss_chn.s32DevId, g_vpss_chn.s32ChnId, ret);

	ret = RK_MPI_SYS_Bind(&g_vpss_chn, &g_venc_chn);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_SYS_Bind(VPSS -> VENC) 失败 返回 0x%x\n", ret);
		return -1;
	}
	printf("[mpi] RK_MPI_SYS_Bind VPSS(%d,%d) -> VENC(%d,%d) 成功, 返回 0x%x\n",
	       g_vpss_chn.s32DevId, g_vpss_chn.s32ChnId, g_venc_chn.s32DevId, g_venc_chn.s32ChnId,
	       ret);
	return 0;
}

static int rtsp_init(void) {
	g_rtsp_demo = create_rtsp_demo(RTSP_PORT);
	if (!g_rtsp_demo) {
		printf("[mpi] [错误] create_rtsp_demo(%d) 返回空，端口可能被占用\n", RTSP_PORT);
		return -1;
	}
	g_rtsp_session = rtsp_new_session(g_rtsp_demo, RTSP_PATH);
	if (!g_rtsp_session) {
		printf("[mpi] [错误] rtsp_new_session(%s) 返回空\n", RTSP_PATH);
		return -1;
	}
	/* 编码类型必须与 VENC 一致：H265 就传 H265 */
	if (rtsp_set_video(g_rtsp_session, RTSP_CODEC_ID_VIDEO_H265, NULL, 0) != 0) {
		printf("[mpi] [错误] rtsp_set_video(RTSP_CODEC_ID_VIDEO_H265) 失败\n");
		return -1;
	}
	rtsp_sync_video_ts(g_rtsp_session, rtsp_get_reltime(), rtsp_get_ntptime());
	printf("[mpi] RKRTSP 服务已启动: rtsp://<板卡IP>:%d%s (H265)\n", RTSP_PORT, RTSP_PATH);
	return 0;
}

/* ---------- 文档声称可取帧的 API 验证：只取 10 帧就退出 ---------- */

static void *vpss_frame_probe(void *arg) {
	int got = 0;
	int fail = 0;

	(void)arg;
	while (!g_quit && got < 10) {
		VIDEO_FRAME_INFO_S frame;
		RK_U8 *vir;
		RK_S32 ret;

		memset(&frame, 0, sizeof(frame));
		ret = RK_MPI_VPSS_GetChnFrame(VPSS_GRP_ID, VPSS_CHN_ID, &frame, 1000);
		if (ret != RK_SUCCESS) {
			if (fail++ < 3)
				printf("[mpi] [取帧] RK_MPI_VPSS_GetChnFrame 失败 返回 0x%x（第 %d 次尝试）\n",
				       ret, fail);
			usleep(100 * 1000);
			continue;
		}

		/* 硬件写过的内存，CPU 回读前先失效 cache */
		RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_TRUE);
		vir = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(frame.stVFrame.pMbBlk);
		printf("[mpi] [取帧] 第 %d 帧: %ux%u 格式=%s vir %ux%u 物理块=%p 虚拟地址=%p 首字节=0x%02x\n",
		       got + 1, frame.stVFrame.u32Width, frame.stVFrame.u32Height,
		       fmt_name(frame.stVFrame.enPixelFormat), frame.stVFrame.u32VirWidth,
		       frame.stVFrame.u32VirHeight, frame.stVFrame.pMbBlk, vir,
		       vir ? vir[0] : 0);

		ret = RK_MPI_VPSS_ReleaseChnFrame(VPSS_GRP_ID, VPSS_CHN_ID, &frame);
		if (ret != RK_SUCCESS)
			printf("[mpi] [取帧] ReleaseChnFrame 失败 返回 0x%x\n", ret);
		got++;
	}
	printf("[mpi] [取帧] VPSS 取帧线程结束，共取到 %d 帧（证明 GetChnFrame 可用）\n", got);
	return NULL;
}

/* ---------- 退出清理，stage 越大表示初始化越多 ---------- */
static void teardown(int stage) {
	RK_S32 ret;

	if (stage >= 7) {
		rtsp_del_demo(g_rtsp_demo);
		printf("[mpi] rtsp_del_demo 已调用\n");
		g_rtsp_demo = NULL;
		g_rtsp_session = NULL;
	}
	if (stage >= 6) {
		ret = RK_MPI_SYS_UnBind(&g_vpss_chn, &g_venc_chn);
		printf("[mpi] RK_MPI_SYS_UnBind VPSS->VENC 返回 0x%x\n", ret);
		ret = RK_MPI_SYS_UnBind(&g_vi_chn, &g_vpss_chn);
		printf("[mpi] RK_MPI_SYS_UnBind VI->VPSS 返回 0x%x\n", ret);
	}
	if (stage >= 5) {
		ret = RK_MPI_VENC_StopRecvFrame(VENC_CHN_ID);
		printf("[mpi] RK_MPI_VENC_StopRecvFrame 返回 0x%x\n", ret);
		ret = RK_MPI_VENC_DestroyChn(VENC_CHN_ID);
		printf("[mpi] RK_MPI_VENC_DestroyChn 返回 0x%x\n", ret);
	}
	if (stage >= 4) {
		ret = RK_MPI_VPSS_StopGrp(VPSS_GRP_ID);
		printf("[mpi] RK_MPI_VPSS_StopGrp 返回 0x%x\n", ret);
		ret = RK_MPI_VPSS_DisableChn(VPSS_GRP_ID, VPSS_CHN_ID);
		printf("[mpi] RK_MPI_VPSS_DisableChn 返回 0x%x\n", ret);
		ret = RK_MPI_VPSS_DestroyGrp(VPSS_GRP_ID);
		printf("[mpi] RK_MPI_VPSS_DestroyGrp 返回 0x%x\n", ret);
	}
	if (stage >= 3) {
		ret = RK_MPI_VI_DisableChn(VI_PIPE_ID, VI_CHN_ID);
		printf("[mpi] RK_MPI_VI_DisableChn 返回 0x%x\n", ret);
		ret = RK_MPI_VI_DisableDev(VI_DEV_ID);
		printf("[mpi] RK_MPI_VI_DisableDev 返回 0x%x\n", ret);
	}
	if (stage >= 2) {
		ret = RK_MPI_SYS_Exit();
		printf("[mpi] RK_MPI_SYS_Exit 返回 0x%x\n", ret);
	}
	if (stage >= 1) {
		ret = SAMPLE_COMM_ISP_Stop(VI_DEV_ID);
		printf("[mpi] SAMPLE_COMM_ISP_Stop 返回 0x%x\n", ret);
	}
}

int main(int argc, char *argv[]) {
	VENC_STREAM_S stream;
	pthread_t probe_tid;
	int stage = 0;
	int have_probe = 0;
	int stream_ok = 0;
	int first_logged = 0;
	int nals_logged = 0;
	uint64_t t_report;
	int frames = 0;
	uint64_t bytes = 0;
	RK_S32 ret;

	(void)argc;
	(void)argv;
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);
	/* rtsp_demo 向已断开的客户端写数据时会产生 SIGPIPE，必须忽略否则进程会被杀掉 */
	signal(SIGPIPE, SIG_IGN);

	printf("[mpi] ==== 开始验证 RKMPI 文档链路: ISP -> VI -> VPSS -> VENC -> RKRTSP ====\n");

	/* 1. ISP 必须最先起来，否则画面偏暗偏色 */
	ret = SAMPLE_COMM_ISP_Init(VI_DEV_ID, RK_AIQ_WORKING_MODE_NORMAL, RK_FALSE,
	                           (RK_CHAR *)IQ_FILE_DIR);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] SAMPLE_COMM_ISP_Init 失败 返回 0x%x，检查 IQ 目录 %s\n", ret,
		       IQ_FILE_DIR);
		return 1;
	}
	ret = SAMPLE_COMM_ISP_Run(VI_DEV_ID);
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] SAMPLE_COMM_ISP_Run 失败 返回 0x%x\n", ret);
		SAMPLE_COMM_ISP_Stop(VI_DEV_ID);
		return 1;
	}
	stage = 1;
	printf("[mpi] ISP 初始化并启动成功, 返回 0x%x\n", ret);

	/* 2. MPI 系统初始化 */
	ret = RK_MPI_SYS_Init();
	if (ret != RK_SUCCESS) {
		printf("[mpi] [错误] RK_MPI_SYS_Init 失败 返回 0x%x\n", ret);
		teardown(stage);
		return 1;
	}
	stage = 2;
	printf("[mpi] RK_MPI_SYS_Init 成功, 返回 0x%x\n", ret);

	/* 3~5. VI / VPSS / VENC */
	if (vi_init() < 0) {
		teardown(stage);
		return 1;
	}
	stage = 3;
	if (vpss_init() < 0) {
		teardown(stage);
		return 1;
	}
	stage = 4;
	if (venc_init() < 0) {
		teardown(stage);
		return 1;
	}
	stage = 5;

	/* 6. 建立硬件绑定，数据流从此在 MPI 内部直通 */
	if (bind_chn() < 0) {
		teardown(stage);
		return 1;
	}
	stage = 6;

	/* 7. RTSP 服务 */
	if (rtsp_init() < 0) {
		teardown(stage);
		return 1;
	}
	stage = 7;

	/* 8. 文档取帧 API 的独立验证线程 */
	if (pthread_create(&probe_tid, NULL, vpss_frame_probe, NULL) == 0)
		have_probe = 1;
	else
		printf("[mpi] [警告] 创建 VPSS 取帧线程失败\n");

	/* 9. 主循环：取码流 -> 推 RTSP */
	memset(&stream, 0, sizeof(stream));
	/* 码流可能存在多个 pack，多留一些空间避免越界写坏堆 */
	stream.pstPack = (VENC_PACK_S *)malloc(sizeof(VENC_PACK_S) * 16);
	if (!stream.pstPack) {
		printf("[mpi] [错误] 分配码流 pack 结构失败\n");
		teardown(stage);
		return 1;
	}

	printf("[mpi] 进入取流主循环，Ctrl+C 退出\n");
	t_report = now_ms();

	while (!g_quit) {
		RK_U32 i, total = 0;

		ret = RK_MPI_VENC_GetStream(VENC_CHN_ID, &stream, 1000);
		if (ret != RK_SUCCESS) {
			if (!stream_ok)
				printf("[mpi] [警告] RK_MPI_VENC_GetStream 返回 0x%x\n", ret);
			continue;
		}
		stream_ok = 1;

		if (!first_logged) {
			first_logged = 1;
			printf("[mpi] 首个码流: seq %u, 包数 %u\n", stream.u32Seq, stream.u32PackCount);
		}

		/* 逐包取出码流数据，走文档说的 MB -> 虚拟地址 路线 */
		for (i = 0; i < stream.u32PackCount && i < 16; i++) {
			VENC_PACK_S *pack = &stream.pstPack[i];
			RK_U8 *data = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(pack->pMbBlk);

			if (!data || pack->u32Len == 0)
				continue;

			if (nals_logged < 3 && pack->u32Len > 8) {
				/* H265：起始码 0x00000001 后第一个字节右移 1 位即 nal_unit_type */
				printf("[mpi] 第 %d 个码流包: 长度 %u 字节, 首 8 字节 %02x %02x %02x %02x %02x %02x %02x %02x, NAL 类型 %d\n",
				       nals_logged + 1, pack->u32Len, data[0], data[1], data[2], data[3],
				       data[4], data[5], data[6], data[7], (data[4] >> 1) & 0x3f);
				nals_logged++;
			}

			if (g_rtsp_session)
				rtsp_tx_video(g_rtsp_session, data, pack->u32Len, pack->u64PTS);
			total += pack->u32Len;
		}

		if (g_rtsp_demo)
			rtsp_do_event(g_rtsp_demo);

		if (total) {
			frames++;
			bytes += total;
		}

		ret = RK_MPI_VENC_ReleaseStream(VENC_CHN_ID, &stream);
		if (ret != RK_SUCCESS)
			printf("[mpi] [警告] RK_MPI_VENC_ReleaseStream 返回 0x%x\n", ret);

		if (now_ms() - t_report >= 2000) {
			uint64_t elapsed = now_ms() - t_report;
			printf("[mpi] 统计: %d 帧 / %llu ms => %d fps, 码流 %llu 字节\n", frames,
			       (unsigned long long)elapsed,
			       (int)((uint64_t)frames * 1000 / (elapsed ? elapsed : 1)),
			       (unsigned long long)bytes);
			frames = 0;
			bytes = 0;
			t_report = now_ms();
		}
	}

	printf("[mpi] 收到退出信号，开始清理\n");
	if (have_probe)
		pthread_join(probe_tid, NULL);
	free(stream.pstPack);
	teardown(stage);
	printf("[mpi] 退出完成\n");
	return 0;
}
