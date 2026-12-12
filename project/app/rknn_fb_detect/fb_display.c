#include "fb_display.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    FB_FMT_RGB565 = 0,
    FB_FMT_XRGB8888 = 1,
    FB_FMT_BGR888 = 2,
};

struct fb_display {
    int fd;
    uint8_t *mem;
    size_t mem_size;
    int width;
    int height;
    int bpp;
    size_t line_len;
    int fmt;

    /* 当前几何参数：源图尺寸与显示区域 */
    int src_w;
    int src_h;
    int disp_w;
    int disp_h;
    int off_x;
    int off_y;
    int *xmap;
    int *ymap;
    int map_w;
    int map_h;
};

/* BT.601 limited range 的定点色度分量表 */
static int32_t g_rv[256], g_gu[256], g_gv[256], g_bu[256];
static int g_tab_ready = 0;

static void color_tab_init(void) {
    int i;
    if (g_tab_ready)
        return;
    for (i = 0; i < 256; i++) {
        int c = i - 128;
        g_rv[i] = 409 * c;
        g_gu[i] = -100 * c;
        g_gv[i] = -208 * c;
        g_bu[i] = 516 * c;
    }
    g_tab_ready = 1;
}

static inline uint8_t clamp8(int v) {
    if (v < 0)
        return 0;
    if (v > 255)
        return 255;
    return (uint8_t)v;
}

fb_display_t *fb_open(const char *dev) {
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    fb_display_t *fb;

    fb = (fb_display_t *)calloc(1, sizeof(*fb));
    if (!fb)
        return NULL;

    fb->fd = open(dev, O_RDWR);
    if (fb->fd < 0) {
        fprintf(stderr, "[fb] 打开 %s 失败: %s\n", dev, strerror(errno));
        free(fb);
        return NULL;
    }

    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(fb->fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        fprintf(stderr, "[fb] 获取屏幕参数失败: %s\n", strerror(errno));
        close(fb->fd);
        free(fb);
        return NULL;
    }

    fb->width = (int)var.xres;
    fb->height = (int)var.yres;
    fb->bpp = (int)var.bits_per_pixel;
    fb->line_len = fix.line_length ? fix.line_length : (size_t)fb->width * (fb->bpp / 8);

    switch (fb->bpp) {
    case 16:
        fb->fmt = FB_FMT_RGB565;
        break;
    case 24:
        fb->fmt = FB_FMT_BGR888;
        break;
    case 32:
        fb->fmt = FB_FMT_XRGB8888;
        break;
    default:
        fprintf(stderr, "[fb] 不支持的 bpp=%d\n", fb->bpp);
        close(fb->fd);
        free(fb);
        return NULL;
    }

    fb->mem_size = fix.smem_len ? fix.smem_len : fb->line_len * (size_t)fb->height;
    fb->mem = (uint8_t *)mmap(NULL, fb->mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mem == MAP_FAILED) {
        fprintf(stderr, "[fb] mmap 失败: %s\n", strerror(errno));
        close(fb->fd);
        free(fb);
        return NULL;
    }

    color_tab_init();
    memset(fb->mem, 0, fb->mem_size);

    printf("[fb] %dx%d %dbpp stride=%zu\n", fb->width, fb->height, fb->bpp, fb->line_len);
    return fb;
}

void fb_close(fb_display_t *fb) {
    if (!fb)
        return;
    if (fb->mem && fb->mem != MAP_FAILED)
        munmap(fb->mem, fb->mem_size);
    if (fb->fd >= 0)
        close(fb->fd);
    free(fb->xmap);
    free(fb->ymap);
    free(fb);
}

int fb_width(fb_display_t *fb) {
    return fb ? fb->width : 0;
}

int fb_height(fb_display_t *fb) {
    return fb ? fb->height : 0;
}

int fb_get_view(fb_display_t *fb, int *off_x, int *off_y, int *disp_w, int *disp_h) {
    if (!fb)
        return -1;
    if (off_x)
        *off_x = fb->off_x;
    if (off_y)
        *off_y = fb->off_y;
    if (disp_w)
        *disp_w = fb->disp_w;
    if (disp_h)
        *disp_h = fb->disp_h;
    return 0;
}

void fb_fill_rect(fb_display_t *fb, int x, int y, int w, int h, uint32_t rgb) {
    int x0, y0, x1, y1, dy;

    if (!fb || !fb->mem || w <= 0 || h <= 0)
        return;

    x0 = x < 0 ? 0 : x;
    y0 = y < 0 ? 0 : y;
    x1 = x + w > fb->width ? fb->width : x + w;
    y1 = y + h > fb->height ? fb->height : y + h;
    if (x0 >= x1 || y0 >= y1)
        return;

    for (dy = y0; dy < y1; dy++) {
        int dx;
        if (fb->fmt == FB_FMT_XRGB8888) {
            uint32_t *row = (uint32_t *)(fb->mem + (size_t)dy * fb->line_len);
            for (dx = x0; dx < x1; dx++)
                row[dx] = 0xff000000u | (rgb & 0x00ffffffu);
        } else if (fb->fmt == FB_FMT_RGB565) {
            uint16_t *row = (uint16_t *)(fb->mem + (size_t)dy * fb->line_len);
            uint16_t v = (uint16_t)(((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f));
            for (dx = x0; dx < x1; dx++)
                row[dx] = v;
        } else {
            uint8_t *row = fb->mem + (size_t)dy * fb->line_len;
            for (dx = x0; dx < x1; dx++) {
                uint8_t *p = row + (size_t)dx * 3;
                p[0] = (uint8_t)(rgb & 0xff);
                p[1] = (uint8_t)((rgb >> 8) & 0xff);
                p[2] = (uint8_t)((rgb >> 16) & 0xff);
            }
        }
    }
}

/* 重新计算缩放比例与采样表 */
static void fb_update_geometry(fb_display_t *fb, int src_w, int src_h) {
    int i;

    fb->src_w = src_w;
    fb->src_h = src_h;

    if ((int64_t)fb->width * src_h <= (int64_t)fb->height * src_w) {
        fb->disp_w = fb->width;
        fb->disp_h = (int)((int64_t)fb->width * src_h / src_w);
    } else {
        fb->disp_h = fb->height;
        fb->disp_w = (int)((int64_t)fb->height * src_w / src_h);
    }
    if (fb->disp_w < 1)
        fb->disp_w = 1;
    if (fb->disp_h < 1)
        fb->disp_h = 1;

    fb->off_x = (fb->width - fb->disp_w) / 2;
    fb->off_y = (fb->height - fb->disp_h) / 2;

    if (fb->map_w != fb->disp_w) {
        int *nm = (int *)realloc(fb->xmap, sizeof(int) * (size_t)fb->disp_w);
        if (nm) {
            fb->xmap = nm;
            fb->map_w = fb->disp_w;
        }
    }
    if (fb->map_h != fb->disp_h) {
        int *nm = (int *)realloc(fb->ymap, sizeof(int) * (size_t)fb->disp_h);
        if (nm) {
            fb->ymap = nm;
            fb->map_h = fb->disp_h;
        }
    }
    for (i = 0; i < fb->disp_w; i++)
        fb->xmap[i] = (int)((int64_t)i * src_w / fb->disp_w);
    for (i = 0; i < fb->disp_h; i++)
        fb->ymap[i] = (int)((int64_t)i * src_h / fb->disp_h);

    printf("[fb] 画面 %dx%d -> 显示 %dx%d @ (%d,%d)\n", src_w, src_h, fb->disp_w, fb->disp_h, fb->off_x,
           fb->off_y);
}

static inline uint32_t nv12_to_rgb(const uint8_t *yrow, const uint8_t *uvrow, int sx) {
    int u = uvrow[(sx >> 1) << 1];
    int v = uvrow[((sx >> 1) << 1) + 1];
    int yv = yrow[sx] * 298 - 4768;
    int r = clamp8((yv + g_rv[v]) >> 8);
    int g = clamp8((yv + g_gu[u] + g_gv[v]) >> 8);
    int b = clamp8((yv + g_bu[u]) >> 8);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

int fb_show_nv12(fb_display_t *fb, int src_w, int src_h, const uint8_t *y, int y_stride,
                 const uint8_t *uv, int uv_stride) {
    int dy;

    if (!fb || !y || !uv || src_w <= 0 || src_h <= 0)
        return -1;

    if (src_w != fb->src_w || src_h != fb->src_h)
        fb_update_geometry(fb, src_w, src_h);

    if (fb->fmt == FB_FMT_XRGB8888) {
        for (dy = 0; dy < fb->height; dy++) {
            uint32_t *row = (uint32_t *)(fb->mem + (size_t)dy * fb->line_len);
            int sy = dy - fb->off_y;
            if (sy < 0 || sy >= fb->disp_h) {
                memset(row, 0, (size_t)fb->width * 4);
                continue;
            } else {
                const uint8_t *yrow = y + (size_t)fb->ymap[sy] * y_stride;
                const uint8_t *uvrow = uv + (size_t)(fb->ymap[sy] >> 1) * uv_stride;
                int dx;
                if (fb->off_x > 0)
                    memset(row, 0, (size_t)fb->off_x * 4);
                for (dx = 0; dx < fb->disp_w; dx++)
                    row[fb->off_x + dx] = 0xff000000u | nv12_to_rgb(yrow, uvrow, fb->xmap[dx]);
                if (fb->off_x + fb->disp_w < fb->width)
                    memset(row + fb->off_x + fb->disp_w, 0,
                           (size_t)(fb->width - fb->off_x - fb->disp_w) * 4);
            }
        }
    } else if (fb->fmt == FB_FMT_RGB565) {
        for (dy = 0; dy < fb->height; dy++) {
            uint16_t *row = (uint16_t *)(fb->mem + (size_t)dy * fb->line_len);
            int sy = dy - fb->off_y;
            if (sy < 0 || sy >= fb->disp_h) {
                memset(row, 0, (size_t)fb->width * 2);
                continue;
            } else {
                const uint8_t *yrow = y + (size_t)fb->ymap[sy] * y_stride;
                const uint8_t *uvrow = uv + (size_t)(fb->ymap[sy] >> 1) * uv_stride;
                int dx;
                if (fb->off_x > 0)
                    memset(row, 0, (size_t)fb->off_x * 2);
                for (dx = 0; dx < fb->disp_w; dx++) {
                    uint32_t rgb = nv12_to_rgb(yrow, uvrow, fb->xmap[dx]);
                    row[fb->off_x + dx] =
                        (uint16_t)(((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f));
                }
                if (fb->off_x + fb->disp_w < fb->width)
                    memset(row + fb->off_x + fb->disp_w, 0,
                           (size_t)(fb->width - fb->off_x - fb->disp_w) * 2);
            }
        }
    } else {
        for (dy = 0; dy < fb->height; dy++) {
            uint8_t *row = fb->mem + (size_t)dy * fb->line_len;
            int sy = dy - fb->off_y;
            if (sy < 0 || sy >= fb->disp_h) {
                memset(row, 0, (size_t)fb->width * 3);
                continue;
            } else {
                const uint8_t *yrow = y + (size_t)fb->ymap[sy] * y_stride;
                const uint8_t *uvrow = uv + (size_t)(fb->ymap[sy] >> 1) * uv_stride;
                int dx;
                if (fb->off_x > 0)
                    memset(row, 0, (size_t)fb->off_x * 3);
                for (dx = 0; dx < fb->disp_w; dx++) {
                    uint32_t rgb = nv12_to_rgb(yrow, uvrow, fb->xmap[dx]);
                    uint8_t *p = row + (size_t)(fb->off_x + dx) * 3;
                    p[0] = (uint8_t)(rgb & 0xff);
                    p[1] = (uint8_t)((rgb >> 8) & 0xff);
                    p[2] = (uint8_t)((rgb >> 16) & 0xff);
                }
                if (fb->off_x + fb->disp_w < fb->width)
                    memset(row + (size_t)(fb->off_x + fb->disp_w) * 3, 0,
                           (size_t)(fb->width - fb->off_x - fb->disp_w) * 3);
            }
        }
    }

    return 0;
}
