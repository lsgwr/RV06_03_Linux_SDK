# RV1106 RGB 屏幕移植记录：AT043TN24 (480x272) + NS2009 触摸

> 分支：`feature/at043tn24-480x272-ns2009`
> 基线：`main`（原 800x480 RGB 屏 + GT1151 电容触摸配置）
> 目标：将原 800x480 屏幕系统完整迁移到 AT043TN24 4.3 寸 480x272 RGB 屏，包括内核时序、触摸驱动、开机 logo 与 LVGL 应用。

---

## 1. 目标硬件参数

AT043TN24 V.1（4.3 寸 TFT，RGB565/666 并口，DE 模式）：

| 参数 | 值 |
|---|---|
| 分辨率 | 480 x 272 |
| 像素时钟 | 9 MHz（59.94 Hz） |
| 水平总周期 | 525（HFP=2, HSW=41, HBP=2） |
| 垂直总周期 | 286（VFP=2, VSW=10, VBP=2） |
| 同步极性 | HSYNC / VSYNC 低有效 |
| DE | 高有效 |
| 像素采样 | 数据在 DCLK 上升沿被面板采样 |
| 触摸 | NS2009 电阻触摸，I2C（0x48） |

参考验证工程：ESP32-S3 `d04_rgb_panel_AT043TN24`（16 线 RGB565，`pclk_active_neg=true`，DE 模式），确认面板本身工作正常。

## 2. 设备树修改

### 2.1 屏幕时序（rv1106g-lubancat-screen-rgb.dtsi）

- 原 800x480@33.7MHz 时序替换为 AT043TN24 480x272@9MHz：
  `clock-frequency=9000000`，HBP/HFP/VBP/VFP 均为 2，`hsync-len=41`，`vsync-len=10`。
- 极性（几轮实测迭代后的最终值）：

```dts
hsync-active = <0>;        /* 低有效 */
vsync-active = <0>;        /* 低有效 */
de-active = <1>;           /* 高有效（注：Rockchip RGB 驱动实际忽略此项，VOP 固定 DE 高有效，恰好一致） */
pixelclk-active = <1>;     /* 关键修复项，见 §4 */
```

- panel 节点 `compatible = "simple-panel"` + `bus-format = <MEDIA_BUS_FMT_RGB666_1X18>`（P666 输出）。
- 删除了原来的备用 timing1。

### 2.2 触摸（GT1151 → NS2009）

- `i2c2`（100kHz，`i2c2m0_xfer`）下挂 `touchscreen@48`，`compatible = "novatek,ns2009"`。
- 删除 GT1151 的中断/RST GPIO pinctrl（NS2009 为轮询式电阻屏，不需要）。

## 3. NS2009 内核驱动

- 新增 `drivers/input/touchscreen/ns2009.c`（IIO 读取 ADC 四方向电压，换算 X/Y 坐标，压力滤波上报 BTN_TOUCH）。
- 接入 `drivers/input/touchscreen/Kconfig` / `Makefile`（`TOUCHSCREEN_NS2009`）。
- `rv1106_lbc_defconfig` 启用 `CONFIG_TOUCHSCREEN_NS2009=y`。

## 4. 显示调试历程（花屏 → 正常）

| 阶段 | 现象 | 原因 / 处理 |
|---|---|---|
| 1 | 屏幕全灰无内容 | U-Boot 无显示配置、内核无 fbcon、无 console=tty0。启用 `CONFIG_FRAMEBUFFER_CONSOLE` + bootargs 加 `console=tty0` 后屏幕出字，链路打通 |
| 2 | 文字有重影/错位 | 像素时钟采样沿错误。内核 `panel-simple` 的 AT043TN24 条目要求 `DRM_BUS_FLAG_PIXDATA_DRIVE_POSEDGE`，对应 DT `pixelclk-active=<1>`；修改后实测显示正常 |
| 3 | 日志滚屏影响观察 | 验证完成后从 bootargs 移除 `console=tty0`，日志仅走串口 `ttyFIQ0` |

> 说明：Rockchip VOP 对 dclk 有反相 quirk（`rockchip_drm_vop.c` 中 `dclk_inv = !dclk_inv`），DT 值与最终硬件极性并非直通关系，以实机验证为准。

## 5. 开机"学乐思科技"logo

沿用旧 800x480 系统的方案——内核 fbcon logo（`CONFIG_LOGO` + 自定义 `logo_linux_clut224.ppm`）：

- 从旧 SDK（luckfox-pico）取原 239x233 logo，缩放后居中放在 480x256 白底画布上，替换 `drivers/video/logo/logo_linux_clut224.ppm`。
- **注意两点坑**：
  - `pnmtologo` 只接受 ASCII PNM（P3），P6 二进制会构建失败；
  - 画布高度取 256 而非 272：fbcon 要求 logo 高度 ≤ 屏幕行数 x16（272/17=16 行超限会被禁用），256/16=16 行恰好可用。

## 6. LVGL 应用适配（800x480 → 480x272）

- 应用源码：`project/app/lvgl_app_v9`（LVGL v9，`lv_linux_fbdev_create` 读取 `/dev/fb0` 自动适配分辨率，由 `RkLunch.sh` 以 `lvgl_app_v9 -M 0 &` 启动，安装于 `/oem/usr/bin/`）。
- GUI Guider 生成代码 `gui-guider/generated/setup_scr_screen.c` 中 800x480 坐标全部写死，手动重排：
  - screen 尺寸 800x480 → 480x272；
  - 画布 746x244@(34,24) → 456x120@(12,6)；
  - R/G/B 滑条三行（y=132/170/208，滑条 286x12，加减按钮 26x20，数值标签右置）；
  - "Set Color" 按钮 100x50@(182,350) → 120x30@(180,236)。
- 触摸走 evdev（NS2009 对应 `/dev/input/event*`），必要时可用 `LV_LINUX_EVDEV_CALIBRATION` 校准。
- 依赖库 `libstdc++.so.6`、`libgcc_s.so.1` 在 rootfs `/lib` 中已存在，无需额外处理。

## 7. 构建系统修复

1. **Buildroot fakeroot 失败**（`chown: Operation not permitted`）：
   `buildroot/fs/common.mk` 的 fakeroot 脚本 shebang 由 `#!/bin/sh`（dash 会清空 `LD_PRELOAD`）改为 `#!/bin/bash`。
2. **`build.sh firmware` 打包失败**（`tar: usr/bin/iptables-xml: Permission denied`）：
   rootfs tarball 内含绝对符号链接（`usr/bin/iptables-xml -> /usr/sbin/xtables-legacy-multi`），对已存在的解包目录二次 `tar xf` 时 tar 会沿绝对路径写宿主机文件。在 `__PACKAGE_ROOTFS()` 中解包前先 `rm -rf` 旧目录，保证干净解包。

## 8. 验证结果

- ✅ 480x272 显示正常，无重影/花屏
- ✅ 开机显示学乐思科技 logo，随后进入 LVGL 界面
- ✅ NS2009 触摸可用
- ✅ 日志仅走串口，屏幕不再滚屏
- ✅ `update.img`（boot + rootfs 单分区方案，SPI NAND）打包成功

## 9. 涉及文件清单

| 文件 | 变更 |
|---|---|
| `sysdrv/source/kernel/arch/arm/boot/dts/rv1106g-lubancat-screen-rgb.dtsi` | 屏幕时序 + 极性 + NS2009 节点 |
| `sysdrv/source/kernel/arch/arm/boot/dts/rv1106g-lubancat-rv06.dts` | bootargs console 调整 |
| `sysdrv/source/kernel/drivers/input/touchscreen/ns2009.c` | 新增驱动 |
| `sysdrv/source/kernel/drivers/input/touchscreen/Kconfig` / `Makefile` | 驱动接入 |
| `sysdrv/source/kernel/arch/arm/configs/rv1106_lbc_defconfig` | NS2009 / LOGO / FBCON |
| `sysdrv/source/kernel/drivers/video/logo/logo_linux_clut224.ppm` | 480x256 开机 logo |
| `project/app/lvgl_app_v9/gui-guider/generated/setup_scr_screen.c` | 界面重排 480x272 |
| `sysdrv/Makefile` 相关构建链 | fakeroot shebang（buildroot/fs/common.mk） |
| `build.sh` | rootfs 解包前清理旧目录 |

## 10. 提交

- commit：`e0a7753ac` — `feat: 适配 AT043TN24 480x272 屏幕与 NS2009 触摸，移植开机 logo 和 LVGL 界面`（8 文件，+266/−1683）
- 远端：`origin` → `https://github.com/lsgwr/RV06_03_Linux_SDK.git`
