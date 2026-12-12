# rknn_fb_detect: 摄像头实时画面 + NPU 人脸检测框 + fb0 显示（纯用户态）
# RKNN 头文件取自 capture_ai/3rdparty，链接库用 rknn_verify/lib 下从板端拷回的 1.6.0 librknnmrt.so
# 运行时通过 rpath 优先使用 /oem/usr/lib 里的库，保证与板上一致
CROSS_PREFIX ?= ../../../tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-
CC := $(CROSS_PREFIX)gcc

SDK := ../../..
MEDIA := $(SDK)/media
COMMON := $(MEDIA)/samples/example/common
RKNN_INC := ../capture_ai/3rdparty/rknpu2/include
RKNN_LIB := ../rknn_verify/lib

CFLAGS += -O2 -g -Wall -DISP_HW_V30 -DRV1106 -DROCKIT_IVS -DROCKCOMBO -DUAPI2
CFLAGS += -I. -I$(COMMON) -I$(COMMON)/isp3.x -I$(MEDIA)/out/include -I$(RKNN_INC)
CFLAGS += -I$(MEDIA)/out/include/rkaiq -I$(MEDIA)/out/include/rkaiq/uAPI2
CFLAGS += -I$(MEDIA)/out/include/rkaiq/common -I$(MEDIA)/out/include/rkaiq/xcore
CFLAGS += -I$(MEDIA)/out/include/rkaiq/algos -I$(MEDIA)/out/include/rkaiq/iq_parser
CFLAGS += -I$(MEDIA)/out/include/rkaiq/iq_parser_v2

LDFLAGS += -L$(MEDIA)/out/lib -L$(RKNN_LIB) -Wl,--enable-new-dtags -Wl,-rpath,/oem/usr/lib
LDLIBS += $(COMMON)/lib/libsample_comm.a -lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm \
          -lrknnmrt -lpthread -lm -ldl

OBJS := main.o fb_display.o
TARGET := rknn_fb_detect

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
