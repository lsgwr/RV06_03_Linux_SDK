# mpi_verify —— RKMPI 链路验证示例（RV1106）

对应用例：验证 Luckfox wiki《RKMPI》文档描述的"纯用户态视频链路"是否真的能在 RV1106 上跑通：

<https://wiki.luckfox.com/zh/Luckfox-Pico-RV1106/RKMPI>

程序不改内核、不改驱动、不改设备树，全部通过 rockit 用户态接口 + RKRTSP 库实现。

## 1. 原理

### 1.1 数据链路

```
SC3336 摄像头
   │  硬件 ISP（3A / IQ 文件）
   ▼
VI  (dev0 / pipe0 / chn1, 800x480, NV12)
   │  RK_MPI_SYS_Bind
   ▼
VPSS (grp0 / chn0, RGA 缩放 + 格式转换, 800x480 NV12)
   │  RK_MPI_SYS_Bind                └──(旁路) RK_MPI_VPSS_GetChnFrame 取帧线程
   ▼
VENC (chn0, H.265 CBR 2048Kbps, GOP 30, NORMALP)
   │  RK_MPI_VENC_GetStream
   ▼
RKRTSP (rtsp_demo, :554 /live/0)
   │  rtsp_tx_video + rtsp_do_event
   ▼
局域网客户端（VLC / ffplay / 自研 RTSP 客户端）
```

### 1.2 关键点

| 环节 | 做法 | 说明 |
|---|---|---|
| ISP | `SAMPLE_COMM_ISP_Init(0, NORMAL, RK_FALSE, "/oem/usr/share/iqfiles")` + `SAMPLE_COMM_ISP_Run(0)` | 没有 3A，画面会偏暗偏色；必须在 `RK_MPI_SYS_Init()` 之后建 VI 之前完成 |
| VI | dev0/pipe0/**chn1**，`RK_FMT_YUV420SP`，`u32Depth≥1` | chn1 是本板可用通道；`u32Depth=0` 时 `VPSS_GetChnFrame` 取不到帧 |
| 绑定 | `RK_MPI_SYS_Bind`：VI→VPSS、VPSS→VENC | 绑定后无需手工搬运帧，硬件流水线直通 |
| 取码流 | `RK_MPI_VENC_GetStream(chn, &st, 2000)` → `RK_MPI_MB_Handle2VirAddr(pMbBlk)` → `rtsp_tx_video` → `RK_MPI_VENC_ReleaseStream` | 该 SDK 的 `u32Offset` 不要叠加，返回指针已是可用首地址，加 offset 会破坏 NAL 解析 |
| 推流时间戳 | `rtsp_sync_video_ts(pts, 90000, 0)` | 时间戳单位 90kHz，缺失会导致客户端播放抖动 |
| 编码类型 | VENC 用 `RK_VIDEO_ID_HEVC` → RTSP 必须用 `RTSP_CODEC_ID_VIDEO_H265` | 两边不一致客户端解析失败 |

## 2. 编译

```bash
cd project/app/mpi_verify
make            # 产物 mpi_verify（约 100KB）
make clean
```

交叉工具链与依赖库由 Makefile 固定：

- 工具链：`tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-`
- 链接：`libsample_comm.a`、`-lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm`、`librtsp.a`
- 运行时库路径：`-Wl,-rpath,/oem/usr/lib`

## 3. 使用

```bash
# 上传
scp mpi_verify root@172.32.0.93:/userdata/

# 板端：让出摄像头（摄像头是独占资源）
killall lvgl_app_v9 cam_fb_player rknn_fb_detect 2>/dev/null

# 运行（前台观察日志，Ctrl+C 退出）
/userdata/mpi_verify

# 或者后台运行
(nohup /userdata/mpi_verify > /tmp/mpi.log 2>&1 &)
```

程序**无命令行参数**，采集/编码参数都在源文件顶部宏定义里（`IMG_WIDTH/IMG_HEIGHT`、`VENC_BITRATE_KBPS`、`VENC_GOP`、`RTSP_PORT`、`RTSP_PATH`）。

拉流（PC 端）：

```bash
vlc rtsp://172.32.0.93/live/0
# 或
ffplay -rtsp_transport tcp rtsp://172.32.0.93/live/0
```

停止：`Ctrl+C`（SIGINT/SIGTERM 会逆序 UnBind、Destroy 各模块并释放 554 端口）或 `killall mpi_verify`。

## 4. 验证方法

```bash
# 1) 编码帧率
grep 统计 /tmp/mpi.log | tail -3
#   [mpi] 统计: 60 帧 / 2000 ms => 30 fps, 码流 262245 字节

# 2) 端口监听
netstat -ltn | grep 554
#   tcp 0 0 0.0.0.0:554 0.0.0.0:* LISTEN

# 3) VPSS 取帧 API（程序启动时会自动跑一次，只取 10 帧）
grep -E 'VPSS|取帧' /tmp/mpi.log
#   第 10 帧: 800x480 格式=RK_FMT_YUV420SP(NV12) 虚拟地址=0x... 首字节=0x34

# 4) 码流有效性（PC 端）
ffprobe -rtsp_transport tcp rtsp://172.32.0.93/live/0 -show_streams
#   期望看到 codec_name=hevc, width=800, height=480
```

## 5. 实测结果（1000M 局域网，室温）

| 项目 | 结果 |
|---|---|
| 各模块初始化 | ISP/SYS/VI/VPSS/VENC/Bind/RTSP 全部返回 `0x0` |
| 编码帧率 | 稳定 **30 fps**，每 2 秒约 200~280KB |
| 码流 | H.265，SDP `a=rtpmap:96 H265/90000`，sprop-vps 与编码器首包一致 |
| 拉流 | 4 秒收到 253 个 RTP 包 / 271KB，FU 分片与单 NAL 均可正常重组 |
| 退出 | 全部 Destroy 返回 `0x0`，无残留进程，554 立即释放 |

## 6. 注意事项（踩坑记录）

1. **必须忽略 SIGPIPE**：客户端 TEARDOWN/断线时 `rtsp_tx_video` 触发 SIGPIPE，不忽略进程会被 141 杀掉。
2. **一个 session 只服务一个客户端**：第二个客户端 PLAY 会返回 `454 Session Not Found`，需要自己为每个客户端建 session。
3. **摄像头独占**：与 `rkipc`、`cam_fb_player`、`rknn_fb_detect` 不能同时运行。
4. **`u32Offset` 不要叠加**（见 1.2 表格）。
5. 文档《RKMPI》里示例代码有若干笔误（结构体字段 `s32DevID/s32ChnID` 实际为 `s32DevId/s32ChnId`、VPSS 绑定处 `enModId` 写成 `RK_ID_VI`、`RK_MPI_VENC_SendFrame` 首参应为通道号），本程序按实际头文件为准；文档"约 23fps"在本板上实测为 30fps。
