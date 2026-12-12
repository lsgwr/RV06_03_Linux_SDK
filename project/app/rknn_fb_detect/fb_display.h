/* Linux framebuffer 显示：把 NV12 图像等比缩放后直接写入 /dev/fb0 */
#ifndef FB_DISPLAY_H
#define FB_DISPLAY_H

#include <stdint.h>

typedef struct fb_display fb_display_t;

fb_display_t *fb_open(const char *dev);
void fb_close(fb_display_t *fb);

/* 把一帧 NV12 显示到屏幕（等比缩放并居中，其余区域填黑） */
int fb_show_nv12(fb_display_t *fb, int src_w, int src_h, const uint8_t *y, int y_stride,
                 const uint8_t *uv, int uv_stride);

int fb_width(fb_display_t *fb);
int fb_height(fb_display_t *fb);

/* 取当前画面在屏幕上的摆放区域（由最近一次 fb_show_nv12 计算得出），
 * 供叠加绘制时做“源图坐标 -> 屏幕坐标”的映射 */
int fb_get_view(fb_display_t *fb, int *off_x, int *off_y, int *disp_w, int *disp_h);

/* 在屏幕上填充矩形（坐标已是屏幕坐标，内部做裁剪），rgb 形如 0xRRGGBB */
void fb_fill_rect(fb_display_t *fb, int x, int y, int w, int h, uint32_t rgb);

#endif
