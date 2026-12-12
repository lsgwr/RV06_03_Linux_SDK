# rknn_rtsp_detect: 人脸检测 + 画面烧框 + H.265 编码 + RTSP 推流（纯用户态）
# 复用 mpi_verify 的 MPI/RTSP 骨架与 rknn_fb_detect 的 RKNN 推理代码
# RKNN 头文件取自 capture_ai/3rdparty，链接库用 rknn_verify/lib 下从板端拷回的 1.6.0 librknnmrt.so
CROSS_PREFIX ?= ../../../tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-
CC := $(CROSS_PREFIX)gcc

SDK := ../../..
MEDIA := $(SDK)/media
COMMON := $(MEDIA)/samples/example/common
RKNN_INC := ../capture_ai/3rdparty/rknpu2/include
RKNN_LIB := ../rknn_verify/lib

CFLAGS += -O2 -g -Wall -Wextra -DISP_HW_V30 -DRV1106 -DROCKIT_IVS -DROCKCOMBO -DUAPI2
CFLAGS += -I. -I$(COMMON) -I$(COMMON)/isp3.x -I$(MEDIA)/out/include -I$(RKNN_INC)
CFLAGS += -I$(MEDIA)/out/include/rkaiq -I$(MEDIA)/out/include/rkaiq/uAPI2
CFLAGS += -I$(MEDIA)/out/include/rkaiq/common -I$(MEDIA)/out/include/rkaiq/xcore
CFLAGS += -I$(MEDIA)/out/include/rkaiq/algos -I$(MEDIA)/out/include/rkaiq/iq_parser
CFLAGS += -I$(MEDIA)/out/include/rkaiq/iq_parser_v2

# 板上库在 /oem/usr/lib，rpath 保证非交互 ssh 下也能找到
LDFLAGS += -L$(MEDIA)/out/lib -L$(RKNN_LIB) -Wl,--enable-new-dtags -Wl,-rpath,/oem/usr/lib
LDLIBS += $(COMMON)/lib/libsample_comm.a -lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm \
          -lrtsp -lrknnmrt -lpthread -lm -ldl

OBJS := main.o
TARGET := rknn_rtsp_detect

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
