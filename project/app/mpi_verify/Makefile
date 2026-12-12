# mpi_verify: 验证 RKMPI 文档链路（ISP->VI->VPSS->VENC->RKRTSP）
CROSS_PREFIX ?= ../../../tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-
CC := $(CROSS_PREFIX)gcc

SDK := ../../..
MEDIA := $(SDK)/media
COMMON := $(MEDIA)/samples/example/common

CFLAGS += -O2 -g -Wall -DISP_HW_V30 -DRV1106 -DROCKIT_IVS -DROCKCOMBO -DUAPI2
CFLAGS += -I. -I$(COMMON) -I$(COMMON)/isp3.x -I$(MEDIA)/out/include
CFLAGS += -I$(MEDIA)/out/include/rkaiq -I$(MEDIA)/out/include/rkaiq/uAPI2
CFLAGS += -I$(MEDIA)/out/include/rkaiq/common -I$(MEDIA)/out/include/rkaiq/xcore
CFLAGS += -I$(MEDIA)/out/include/rkaiq/algos -I$(MEDIA)/out/include/rkaiq/iq_parser
CFLAGS += -I$(MEDIA)/out/include/rkaiq/iq_parser_v2

# 板上库在 /oem/usr/lib，rpath 保证非交互 ssh 下也能找到
LDFLAGS += -L$(MEDIA)/out/lib -Wl,-rpath,/oem/usr/lib
LDLIBS += $(COMMON)/lib/libsample_comm.a -lrockit_full -lrockchip_mpp -lrkaiq -lrga -ldrm -lrtsp
LDLIBS += -lpthread -lm -ldl

OBJS := main.o
TARGET := mpi_verify

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
