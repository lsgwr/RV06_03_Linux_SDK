/*
 * RV1106 摄像头实时预览到 RGB 屏幕（纯用户态）
 *
 * 链路：VI(SC3336 NV12) -> CPU 等比缩放/颜色转换 -> /dev/fb0
 *
 * 运行前需停掉占用摄像头的进程：killall rkipc; killall lvgl_app_v9
 */
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "sample_comm.h"

#include "fb_display.h"

static volatile int g_quit = 0;

static void sig_handler(int sig) {
	(void)sig;
	g_quit = 1;
}

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void usage(const char *name) {
	printf("用法: %s [选项]\n", name);
	printf("\t-a <dir>  IQ 文件目录 (默认 /oem/usr/share/iqfiles)\n");
	printf("\t-d <dev>  framebuffer 设备 (默认 /dev/fb0)\n");
	printf("\t-w <w>    取流宽 (默认等于屏幕宽)\n");
	printf("\t-h <h>    取流高 (默认等于屏幕高)\n");
	printf("\t-c <chn>  VI 通道号 (默认 1，RGB 屏请保持 1)\n");
	printf("\t-I <id>   摄像头编号 (默认 0)\n");
	printf("\t-?        显示本帮助\n");
}

int main(int argc, char *argv[]) {
	SAMPLE_VI_CTX_S vi;
	fb_display_t *fb = NULL;
	const char *fbdev = "/dev/fb0";
	const char *iq_dir = "/oem/usr/share/iqfiles";
	int cam_w = 0, cam_h = 0;
	int cam_id = 0, vi_chn = 1;
	int frames = 0, fail_logged = 0;
	uint64_t t_last;
	int c;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&vi, 0, sizeof(vi));

	while ((c = getopt(argc, argv, "a:d:w:h:c:I:?")) != -1) {
		switch (c) {
		case 'a':
			iq_dir = optarg;
			break;
		case 'd':
			fbdev = optarg;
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

	/* 先打开屏幕，取流尺寸默认跟随屏幕 */
	fb = fb_open(fbdev);
	if (!fb) {
		fprintf(stderr, "[cam] 打开 %s 失败\n", fbdev);
		return 1;
	}
	if (cam_w <= 0)
		cam_w = fb_width(fb);
	if (cam_h <= 0)
		cam_h = fb_height(fb);
	printf("[cam] 屏幕 %dx%d，取流 %dx%d\n", fb_width(fb), fb_height(fb), cam_w, cam_h);

	/* 3A 必须运行，否则画面偏暗偏色 */
	if (SAMPLE_COMM_ISP_Init(cam_id, RK_AIQ_WORKING_MODE_NORMAL, RK_FALSE, (RK_CHAR *)iq_dir) !=
	    RK_SUCCESS) {
		fprintf(stderr, "[cam] ISP 初始化失败，检查 IQ 目录: %s\n", iq_dir);
		fb_close(fb);
		return 1;
	}
	if (SAMPLE_COMM_ISP_Run(cam_id) != RK_SUCCESS) {
		fprintf(stderr, "[cam] ISP Run 失败\n");
		goto out_isp;
	}

	if (RK_MPI_SYS_Init() != RK_SUCCESS) {
		fprintf(stderr, "[cam] RK_MPI_SYS_Init 失败\n");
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
		fprintf(stderr, "[cam] 创建 VI 通道失败（请检查 -w/-h 是否被 ISP 支持）\n");
		goto out_sys;
	}
	printf("[cam] VI 已创建: %dx%d chn %d\n", cam_w, cam_h, vi_chn);
	printf("[cam] 开始预览，Ctrl+C 退出\n");

	t_last = now_ms();

	while (!g_quit) {
		VIDEO_FRAME_INFO_S frame;
		RK_U8 *base;
		RK_U32 vir_w, vir_h;
		RK_S32 r;

		r = RK_MPI_VI_GetChnFrame(vi.u32PipeId, vi.s32ChnId, &frame, 1000);
		if (r != RK_SUCCESS) {
			if (!fail_logged) {
				printf("[cam] 取帧失败 0x%x\n", r);
				fail_logged = 1;
			}
			continue;
		}
		fail_logged = 0;

		/* 硬件写完的内存，回读前先失效 cache */
		RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_TRUE);

		base = (RK_U8 *)RK_MPI_MB_Handle2VirAddr(frame.stVFrame.pMbBlk);
		vir_w = frame.stVFrame.u32VirWidth;
		vir_h = frame.stVFrame.u32VirHeight;
		if (base && vir_w && vir_h) {
			fb_show_nv12(fb, frame.stVFrame.u32Width, frame.stVFrame.u32Height, base,
			             (int)vir_w, base + vir_w * vir_h, (int)vir_w);
			frames++;
		}

		RK_MPI_VI_ReleaseChnFrame(vi.u32PipeId, vi.s32ChnId, &frame);

		if (now_ms() - t_last >= 2000) {
			printf("[cam] 帧率 %d fps\n", frames / 2);
			frames = 0;
			t_last = now_ms();
		}
	}

	SAMPLE_COMM_VI_DestroyChn(&vi);
out_sys:
	RK_MPI_SYS_Exit();
out_isp:
	SAMPLE_COMM_ISP_Stop(cam_id);
	fb_close(fb);
	printf("[cam] 退出\n");
	return 0;
}
