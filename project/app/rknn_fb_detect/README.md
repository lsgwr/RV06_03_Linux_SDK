# rknn_fb_detect —— 摄像头 + NPU 人脸检测 + RGB 屏显示示例（RV1106）

对应用例：验证 Luckfox wiki《RKNN》文档描述的"板上部署 .rknn 模型做推理"链路，并把推理结果可视化到 RGB 屏幕：

<https://wiki.luckfox.com/zh/Luckfox-Pico-RV1106/RKNN>

纯用户态实现：rockit VI 取帧 + RKNN 零拷贝推理 + 直接写 framebuffer，不改内核/驱动/设备树。

## 1. 原理

### 1.1 数据链路（双线程解耦）

```
SC3336 → ISP → VI(dev0/pipe0/chn1, 800x480 NV12)
   │
   ├─[取帧/显示线程] 每帧：NV12 → RGB(BT.601) → /dev/fb0 ──→ 屏幕（22~24fps）
   │                                                        └→ 用最近一次检测结果叠加矩形框
   │
   └─[推理线程] 取最近一帧快照（双缓冲 + 背压）
        NV12 → 640x640 RGB888（CPU 最近邻拉伸，直接写进 RKNN 输入 tensor）
        → rknn_run（NPU，约 150ms/次 ≈ 6.5fps）
        → yolov5 解码 + NMS → 框坐标回映射到 800x480
```

- **显示与推理解耦**：推理在独立线程，画面刷新不被 100ms 级推理阻塞；用双缓冲快照 + "上次快照未被消费就不发布"做背压，避免内存暴涨。
- **零拷贝输入**：`rknn_create_mem` + `rknn_set_io_mem` 把 NPU 输入/output 内存直接交给模型，CPU 只做像素转换写入该内存。**本 SDK 的 runtime 1.6.0 上 `rknn_inputs_set` 会返回 -5 `RKNN_ERR_PARAM_INVALID`，必须走零拷贝路径。**
- **显示**：`fb_show_nv12()` 做 BT.601 limited-range 转换、等比居中、黑边填充；随后 `fb_fill_rect()` 把红框（线宽 4px）画进同一块 fb 内存。

### 1.2 模型与后处理

| 项 | 值 |
|---|---|
| 模型 | `yolov5n-face-rv1106.rknn`（板端 `/userdata/`） |
| 输入 | 1×640×640×3，`RKNN_TENSOR_UINT8` |
| 输出 | 3 个 `[1,48,H,W]` INT8 张量，H/W = 80/40/20 |
| 通道布局 | `48 = 3 anchor × 16`，每 anchor：4(box) + 1(obj) + 10(5 关键点) + 1(cls) |
| 人脸类别 | 单类别模型，分类值在偏移 15 |
| anchor | `{4,5,8,10,13,16}` `{23,29,43,55,73,105}` `{146,217,231,300,335,433}` |
| 解码 | `sigmoid` + 反量化（zp/scale 由 `rknn_query(OUTPUT_ATTR)` 得到），obj×cls ≥ 阈值 |
| 后处理 | NMS IoU 0.5，最多 32 个目标 |
| 坐标映射 | 输入是 800x480 **拉伸**到 640x640，框按 x×(800/640)、y×(480/640) 线性回映射 |

> 拉伸而非 letterbox：实现简单、CPU 便宜，代价是侧脸/大角度/暗光时置信度偏低（0.3~0.6）。若需更高检出率可改 letterbox（两边补边）或双线性缩放，CPU 开销会上升。

## 2. 编译

```bash
cd project/app/rknn_fb_detect
make            # 产物 rknn_fb_detect（约 164KB）
make clean
```

- 头文件：`../capture_ai/3rdparty/rknpu2/include/rknn_api.h`
- 链接库：`../rknn_verify/lib/librknnmrt.so`（**从板端 `/oem/usr/lib` 拷回的 1.6.0 版本**，保证编译期 ABI 与运行期一致），运行时 `-Wl,-rpath,/oem/usr/lib` 优先用板上的库。
- 其余同 `cam_fb_player`：`libsample_comm.a`、`-lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm`。

## 3. 使用

```bash
# 上传程序与模型
scp rknn_fb_detect root@172.32.0.93:/userdata/
scp ../capture_ai/model/yolov5n-face-rv1106.rknn root@172.32.0.93:/userdata/

# 板端：让出摄像头和屏幕
killall lvgl_app_v9 cam_fb_player mpi_verify 2>/dev/null

# 运行
/userdata/rknn_fb_detect
# 后台运行
(nohup /userdata/rknn_fb_detect > /tmp/det.log 2>&1 &)
```

### 参数

| 参数 | 说明 | 默认 |
|---|---|---|
| `-m <path>` | 人脸检测模型 | `/userdata/yolov5n-face-rv1106.rknn` |
| `-t <thr>` | 置信度阈值，越低越灵敏、误检越多 | `0.5` |
| `-d <dev>` | framebuffer 设备 | `/dev/fb0` |
| `-a <dir>` | ISP IQ 文件目录 | `/oem/usr/share/iqfiles` |
| `-w/-h` | 取流宽/高 | 等于屏幕宽高（800x480） |
| `-c <chn>` | VI 通道号 | `1` |
| `-I <id>` | 摄像头编号 | `0` |
| `-?` | 帮助 | — |

示例：`/userdata/rknn_fb_detect -t 0.35`（灵敏度更高）、`-w 640 -h 480`（降分辨率提升帧率）。

停止：`Ctrl+C` 或 `killall rknn_fb_detect`（优雅释放 VI、RKNN 上下文与 fb）。

## 4. 验证方法

```bash
# 1) 帧率与检测日志
grep -E '取帧|推理帧率|检测到|叠加' /tmp/det.log | tail -6
#   [det] 取帧/显示 23.1 fps
#   [det] 推理帧率 6.5 fps，平均 150 ms/次
#   [det] 推理 #10：检测到 1 张人脸，耗时 151.6 ms
#   [det]   人脸[0] 置信度 0.84 画面坐标 (438,226)-(631,376)

# 2) 屏幕取证：抓 fb0 回传成 PNG 观察
dd if=/dev/fb0 of=/tmp/d1.raw bs=1536000 count=1     # 800x480x4
scp root@172.32.0.93:/tmp/d1.raw .                   # XRGB8888 裸数据
```

抓到的 raw 转 PNG：每像素 4 字节为 `B,G,R,A`，按行拼成 RGB 后写 PNG 即可（800x480x4 = 1536000 字节）。

判据：画面为真实实时场景（两次抓屏内容不同）、有人脸时出现红色 4px 矩形且位置贴合。

## 5. 实测结果

| 项目 | 结果 |
|---|---|
| 取帧/显示 | 22~24 fps（800x480） |
| 推理 | 147~156 ms/次，约 6.5 fps |
| 检出 | 正脸置信度 0.58~0.84，坐标与屏幕画面一致 |
| 框叠加 | 屏幕可见红色 4px 矩形，准确圈住人脸 |
| 内存 | 双缓冲快照各 576KB，运行稳定 |

单次 150ms 里约 50ms 是 CPU 端 640x640 最近邻转换（与推理线程抢单核），NPU 本身的推理只占一部分。

## 6. 注意事项（踩坑记录）

1. **`rknn_inputs_set` 不可用**（返回 `-5`），必须 `rknn_create_mem` + `rknn_set_io_mem` 零拷贝。
2. **版本并非严格强制一致**：板端 runtime 是 `1.6.0 (2de554906@2024-01-17)`，实测可直接加载 2.3.2 转出的模型（耗时差 <0.2%）；但转换工具版本与 runtime 差异过大仍可能失败，稳妥做法是用 1.6.0 转换。可以用同目录配套的 `../rknn_verify` 工具在板上查询实际 runtime/驱动版本与张量属性。
3. **摄像头独占**，且与 `mpi_verify`、`rkipc` 不能同时运行。
4. **`lvgl_app_v9` 会持续刷 fb0**，必须先 `killall lvgl_app_v9`。
5. 被 `kill -9` 强杀后立刻重启，偶发在 VI 创建处挂住（rockit 残留状态），此时 `reboot` 一次即可恢复。
6. 抓屏时偶发撕裂（显示器写入与 `dd` 并发），多抓几帧即可拿到完整框，不代表实机显示异常。
7. 拉伸输入会降低大角度人脸检出率，需要时改 letterbox。
