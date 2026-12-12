# rknn_verify: 验证 RKNN 文档的板端 NPU 推理流程（含版本匹配对照实验）
# 链接的是从板子上拷回来的 1.6.0 版 librknnmrt.so（放在 lib/ 下），
# 运行时通过 rpath 优先使用 /oem/usr/lib 里的库，保证运行版本与板上一致
CROSS_PREFIX ?= ../../../tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf-
CC := $(CROSS_PREFIX)gcc

RKNN_INC := ../capture_ai/3rdparty/rknpu2/include

CFLAGS += -O2 -g -Wall -I. -I$(RKNN_INC)
# 用 RUNPATH 而不是 RPATH：默认走 /oem/usr/lib（板上 1.6.0），
# 但允许 LD_LIBRARY_PATH 覆盖，方便做 2.3.2 的对照实验
LDFLAGS += -Llib -Wl,--enable-new-dtags -Wl,-rpath,/oem/usr/lib
LDLIBS += -lrknnmrt -lpthread -lm -ldl

OBJS := main.o
TARGET := rknn_verify

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
