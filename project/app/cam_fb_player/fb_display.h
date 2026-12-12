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

#endif
