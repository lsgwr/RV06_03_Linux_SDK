# RV1106 摄像头画面显示到 RGB 屏幕

纯用户态实现：ISP 出图 → 用户态取帧 → YUV 转 RGB → 写 `/dev/fb0`，不改内核、驱动、设备树。

板端实测：`800x480 @ 30fps`，单核 A7 CPU 占用约 61%。

## 1. 方案概述

```
摄像头 SC3336 → ISP/VI（硬件直出 NV12）→ 用户态取帧 → YUV→RGB → /dev/fb0 → RGB 屏
```

- 不经过 RTSP、编码、解码链路。
- 全流程在用户态完成，仅依赖板端已有的 `librockit_full`、`librkaiq`、`librga`。

## 2. 工程结构

| 文件 | 作用 |
|---|---|
| `main.c` | ISP/3A 初始化、VI 创建、取帧循环、帧率统计、信号退出 |
| `fb_display.c` | framebuffer 打开/清屏、等比居中、NV12→RGB、兼容 16/24/32bpp |
| `fb_display.h` | 显示模块接口 |
| `Makefile` | 交叉编译与链接 |

## 3. 关键实现点

1. **ISP/3A 必须初始化**
   调用 `SAMPLE_COMM_ISP_Init()` + `SAMPLE_COMM_ISP_Run()`，IQ 目录 `/oem/usr/share/iqfiles`，否则画面偏暗、偏色。

2. **取流尺寸等于屏幕尺寸**
   `-w/-h` 默认取 framebuffer 宽高（本板 800x480），由 ISP selfpath 硬件缩放，省去 CPU 缩放。

3. **VI 通道号用 1**
   默认 `-c 1`，与 RGB 屏输出场景匹配。

4. **取帧**
   ```c
   RK_MPI_VI_GetChnFrame(vi.u32PipeId, vi.s32ChnId, &frame, 1000);
   ```
   超时 1 秒，失败只记录一次日志并继续循环，不退出进程。

5. **cache 一致性**
   CPU 读取硬件写出的帧之前先失效 cache：
   ```c
   RK_MPI_SYS_MmzFlushCache(frame.stVFrame.pMbBlk, RK_TRUE);
   ```

6. **显示**
   `fb_show_nv12()` 按 BT.601 limited range 转 RGB，等比居中并补黑边，直接写入 `/dev/fb0` 映射内存，支持 16bpp RGB565 / 24bpp BGR888 / 32bpp XRGB8888。

7. **帧缓冲区地址**
   NV12 的 UV 平面地址 = `Y 起始地址 + vir_width * vir_height`，行跨度统一用 `u32VirWidth`。

## 4. 编译

```bash
cd project/app/cam_fb_player
make          # 生成 cam_fb_player
make clean    # 清理
```

Makefile 关键配置：

```make
CROSS_PREFIX ?= ../../../tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-
CFLAGS += -DISP_HW_V30 -DRV1106 -DROCKIT_IVS -DROCKCOMBO -DUAPI2
LDFLAGS += -L$(MEDIA)/out/lib -Wl,-rpath,/oem/usr/lib
LDLIBS += $(COMMON)/lib/libsample_comm.a -lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm -lpthread -lm -ldl
```

## 5. 部署与运行

```bash
# 上传到板端
scp cam_fb_player root@172.32.0.93:/userdata/

# 板端执行：先让出摄像头和 fb0
killall rkipc
killall lvgl_app_v9

# 启动预览
/userdata/cam_fb_player
```

- 退出：`Ctrl+C` 或 `kill <pid>`。
- 需要恢复 RTSP 推流时：`LD_LIBRARY_PATH=/oem/usr/lib /oem/usr/bin/rkipc &`。
- 非交互 ssh 启动板端程序需带 `LD_LIBRARY_PATH=/oem/usr/lib`。

## 6. 参数说明

| 参数 | 说明 | 默认值 |
|---|---|---|
| `-d <dev>` | framebuffer 设备 | `/dev/fb0` |
| `-w <w>` | 取流宽 | 屏幕宽 |
| `-h <h>` | 取流高 | 屏幕高 |
| `-c <chn>` | VI 通道号 | 1 |
| `-I <id>` | 摄像头编号 | 0 |
| `-a <dir>` | IQ 文件目录 | `/oem/usr/share/iqfiles` |
| `-?` | 显示帮助 | — |

示例：

```bash
# 全屏 800x480（默认）
/userdata/cam_fb_player

# 指定取流 640x480，由显示模块等比缩放居中
/userdata/cam_fb_player -w 640 -h 480

# 指定其他屏幕设备
/userdata/cam_fb_player -d /dev/fb1
```

## 7. 验证方法

```bash
# 1) 看帧率日志
grep '\[cam\]' /tmp/cam.log

# 2) 抓屏检查（800x480x4 = 1536000 字节）
dd if=/dev/fb0 of=/tmp/fb1.raw bs=1536000 count=1
sleep 1
dd if=/dev/fb0 of=/tmp/fb2.raw bs=1536000 count=1
cmp -s /tmp/fb1.raw /tmp/fb2.raw && echo SAME || echo DIFF

# 3) 检查是否全黑
tr -d '\000' < /tmp/fb1.raw | wc -c
```

判据：

- 日志稳定输出 `[cam] 帧率 30 fps`；
- 两次抓屏结果不同（画面实时刷新）；
- 非零字节数接近全屏字节数（不是黑屏）。

## 8. 注意事项

- **摄像头独占**：本程序运行期间 `rkipc` 无法启动；反之先用 `killall rkipc` 释放摄像头。
- **必须停掉 `lvgl_app_v9`**：它持续刷新 fb0，否则画面互相覆盖。
- **内存紧张**：板端可用内存约 4MB，不要叠加其他大内存进程。
- 若需要网络推流与本地预览同时存在，只能改为"编码后由其他设备播放"，本板无硬件解码器，无法在本机解回画面。
