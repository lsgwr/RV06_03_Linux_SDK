# rknn_rtsp_detect —— 人脸检测 + 烧框 + RTSP 推流示例（RV1106）

对应用例：把摄像头画面里的人脸检测出来，**把红色框烧进视频画面**，再以 H.265 推流出去，客户端（VLC / ffplay）拉流就能看到"带人脸框"的实时画面：

```
rtsp://172.32.0.93/live/0
```

纯用户态实现，不改内核/驱动/设备树。

## 1. 为什么不用"拉 RTSP 流再标注"

RV1106 **只有硬件编码器、没有硬件解码器**（实测：`/proc/mpp_service/supports-device` 仅 `DEVICE[16]:RKVENC`，MPP 创建 H264/H265 解码器直接报 `mpp unsupported`），无法把 `rkipc` 的推流解码回像素。因此本程序的数据源是**同一颗摄像头的 VI 直取**，标注后重新编码推流，对外地址与 `rkipc` 完全一致（`/live/0`），可以理解为"rkipc 的带 AI 标注替代品"。二者互斥，不能同时运行。

## 2. 原理

### 2.1 数据链路

```
SC3336 → ISP → VI(dev0/pipe0/chn1, 800x480 NV12)
   │
   ├─[编码线程] 每帧：
   │     RK_MPI_SYS_MmzFlushCache(INVALIDATE)
   │     → CPU 在 NV12 的 Y/UV 平面把检测框涂红（4px）
   │     → RK_MPI_SYS_MmzFlushCache(CLEAN)
   │     → RK_MPI_VENC_SendFrame(chn, frame)   ← 用户送帧模式，VENC 不 Bind
   │     → RK_MPI_VENC_GetStream → rtsp_tx_video → RKRTSP(:554 /live/0)
   │
   └─[检测线程] 取最近一帧 → NV12→640x640 RGB888（CPU 最近邻）
        → rknn_run（零拷贝，约 132ms ≈ 7.5fps）
        → yolov5 解码 + NMS → 框存到共享结构（互斥量保护）
```

### 2.2 关键设计

| 点 | 做法 | 原因 |
|---|---|---|
| 框怎么进视频 | **用户送帧模式**：VI 取帧后 CPU 直接改 NV12 像素，再 `RK_MPI_VENC_SendFrame` | 与 rkipc 在 RV1106 上的量产方案（`rkpic_get_vi_draw_send_venc`）一致；不需要 VPSS Bind，改的是自己取到的帧，不会踩坏硬件流水线；OSD 接口在本 SDK 上要额外分配 bitmap 且矩形拼框麻烦 |
| 框颜色 | NV12 直接写：Y≈76、U≈84、V≈255（偏红） | 省掉 YUV→RGB→YUV 来回转换 |
| cache 一致性 | 改像素前后各刷一次 `RK_MPI_SYS_MmzFlushCache` | VI 帧是 DMA 缓冲，CPU 写要 CLEAN、读要 INVALIDATE，否则花屏/不生效 |
| 双线程 | 检测 7.5fps、编码 30fps 独立 | 单核 CPU，推理 132ms 若放在编码循环里会把帧率拖到 7fps |
| 框刷新 | 编码每帧都用"最近一次检测结果"重画 | 框位置随检测更新（约 7.5 次/秒），两帧之间略有滞后，属预期 |

### 2.3 检测模型

| 项 | 值 |
|---|---|
| 模型 | `yolov5n-face-rv1106.rknn` |
| 输入 | 640×640×3 UINT8（800×480 拉伸，坐标线性回映射） |
| 输出 | 3 个 `[1,48,H,W]` INT8，H/W = 80/40/20 |
| 通道布局 | `48 = 3 anchor × 16`：4(box) + 1(obj) + 10(5 关键点) + 1(cls) |
| 阈值 / NMS | 默认 0.5 / 0.5，最多 32 个框 |
| 推理 | 零拷贝 `rknn_create_mem` + `rknn_set_io_mem`（本 runtime 不支持 `rknn_inputs_set`） |

## 3. 编译

```bash
cd project/app/rknn_rtsp_detect
make            # 产物 rknn_rtsp_detect（约 300KB）
make clean
```

- 工具链：`tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-`
- 依赖：`libsample_comm.a`、`-lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm`、`librtsp.a`、`-lrknnmrt`（`../rknn_verify/lib` 下板端 1.6.0 版本）
- 运行时：`-Wl,-rpath,/oem/usr/lib`

## 4. 使用

```bash
# 上传
scp rknn_rtsp_detect root@172.32.0.93:/userdata/
scp ../capture_ai/model/yolov5n-face-rv1106.rknn root@172.32.0.93:/userdata/   # 若板上没有

# 板端：让出摄像头、屏和 554 端口
killall lvgl_app_v9 cam_fb_player mpi_verify rknn_fb_detect rkipc 2>/dev/null

# 运行
/userdata/rknn_rtsp_detect
# 后台
(nohup /userdata/rknn_rtsp_detect > /tmp/rr.log 2>&1 &)
```

PC 端拉流：

```bash
vlc rtsp://172.32.0.93/live/0
# 或
ffplay -rtsp_transport tcp rtsp://172.32.0.93/live/0
```

### 参数

| 参数 | 说明 | 默认 |
|---|---|---|
| `-m <path>` | 人脸检测模型 | `/userdata/yolov5n-face-rv1106.rknn` |
| `-t <thr>` | 置信度阈值 | `0.5` |
| `-p <port>` | RTSP 端口 | `554` |
| `-u <path>` | RTSP 路径 | `/live/0` |
| `-w/-h` | 取流宽高 | `800` / `480` |
| `-I <id>` | 摄像头编号 | `0` |
| `-c <chn>` | VI 通道号 | `1` |
| `-a <dir>` | IQ 文件目录 | `/oem/usr/share/iqfiles` |
| `-o <path>` | 首次画框后 dump 一帧 NV12，便于离线验证 | 关 |
| `-s` | 自检：额外画一个固定框，验证"烧框"链路 | 关 |
| `-?` | 帮助 | — |

`-s` 很有用：即使镜头前没有人，也能确认框确实被编进了码流；`-o` 用于把带框图导出成文件，转 PNG 后肉眼核对。

停止：`Ctrl+C` 或 `killall rknn_rtsp_detect`（会 UnBind/销毁 VENC、关闭 RTSP、释放端口）。

## 5. 实测结果

| 项目 | 结果 |
|---|---|
| 编码/取流 | 30.0 fps 稳定（800×480 H.265 CBR 2Mbps GOP30） |
| 检测 | 7.5 fps，132 ms/次 |
| 推流 | 每 2 秒约 70~240KB，客户端可正常播放 |
| 检出 | 置信度 0.64 / 0.84，坐标如 `(462,131)-(627,281)`，与画面一致 |
| 烧框 | 4px 红色矩形，VLC 中可见，位置贴合人脸 |
| 退出 | 各模块 Destroy 返回 0x0，端口释放，无残留 |

## 6. 注意事项

1. **摄像头与 554 端口独占**：不能与 `rkipc`、`cam_fb_player`、`mpi_verify`、`rknn_fb_detect` 同时运行。
2. **框有滞后**：检测 7.5fps，编码 30fps，快速移动时框落后约 1 帧检测周期（~130ms）。
3. **一个 RTSP session 只服务一个客户端**：第二个客户端会收到 `454 Session Not Found`，需要多客户端时自行按客户端建 session。
4. **必须忽略 SIGPIPE**：客户端断线时写 RTSP 会触发 SIGPIPE，程序已处理。
5. **被 `kill -9` 强杀后立刻重启，偶发卡在 VI 创建**（rockit 残留状态），`reboot` 一次即可恢复。
6. `lvgl_app_v9` 会持续刷 fb0，与本程序不冲突（本程序不写屏），但会抢 CPU，建议 `killall lvgl_app_v9`。
7. 裁剪到低分辨率（如 `-w 640 -h 480`）可降低 CPU 占用，检测框坐标会自动跟随。
