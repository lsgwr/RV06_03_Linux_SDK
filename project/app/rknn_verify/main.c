/*
 * rknn_verify —— 验证 Luckfox RV1106 RKNN wiki 文档的 NPU 部署流程
 *
 * 文档说的是：用 RKNN-Toolkit2 把模型转成 .rknn，板上用 librknnrt / librknnmrt 运行。
 * 本程序用来暴露一个文档没写的关键前提：板端 librknnmrt 的版本必须与模型转换时
 * 使用的 RKNN-Toolkit2 版本匹配。
 *
 * 板端 /oem/usr/lib/librknnmrt.so 实际版本：1.6.0 (2de554906@2024-01-17T14:53:41)
 * 仓库 capture_ai/3rdparty/rknpu2/lib/librknnmrt.so：2.3.2（模型大概率用它转的）
 *
 * 用法：./rknn_verify [模型路径]，默认 /userdata/yolov5n-face-rv1106.rknn
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rknn_api.h"

#define DEFAULT_MODEL   "/userdata/yolov5n-face-rv1106.rknn"
#define LOOP_TIMES      20
#define DUMP_VALUES     10

static const char *err_str(int ret) {
	switch (ret) {
	case RKNN_SUCC:
		return "RKNN_SUCC(0) 成功";
	case RKNN_ERR_FAIL:
		return "RKNN_ERR_FAIL(-1) 执行失败";
	case RKNN_ERR_TIMEOUT:
		return "RKNN_ERR_TIMEOUT(-2) 超时";
	case RKNN_ERR_DEVICE_UNAVAILABLE:
		return "RKNN_ERR_DEVICE_UNAVAILABLE(-3) NPU 设备不可用";
	case RKNN_ERR_MALLOC_FAIL:
		return "RKNN_ERR_MALLOC_FAIL(-4) 内存分配失败";
	case RKNN_ERR_PARAM_INVALID:
		return "RKNN_ERR_PARAM_INVALID(-5) 参数无效";
	case RKNN_ERR_MODEL_INVALID:
		return "RKNN_ERR_MODEL_INVALID(-6) 模型无效/版本不匹配";
	case RKNN_ERR_CTX_INVALID:
		return "RKNN_ERR_CTX_INVALID(-7) 上下文无效";
	case RKNN_ERR_INPUT_INVALID:
		return "RKNN_ERR_INPUT_INVALID(-8) 输入无效";
	case RKNN_ERR_OUTPUT_INVALID:
		return "RKNN_ERR_OUTPUT_INVALID(-9) 输出无效";
	case RKNN_ERR_DEVICE_UNMATCH:
		return "RKNN_ERR_DEVICE_UNMATCH(-10) 设备不匹配，需升级 rknn sdk 与 npu 驱动/固件";
	case RKNN_ERR_INCOMPATILE_PRE_COMPILE_MODEL:
		return "RKNN_ERR_INCOMPATILE_PRE_COMPILE_MODEL(-11) 预编译模型与当前驱动不兼容";
	case RKNN_ERR_INCOMPATILE_OPTIMIZATION_LEVEL_VERSION:
		return "RKNN_ERR_INCOMPATILE_OPTIMIZATION_LEVEL_VERSION(-12) 优化等级与驱动不兼容";
	case RKNN_ERR_TARGET_PLATFORM_UNMATCH:
		return "RKNN_ERR_TARGET_PLATFORM_UNMATCH(-13) 目标平台不匹配";
	default:
		return "未知错误码";
	}
}

static const char *type_str(rknn_tensor_type t) {
	switch (t) {
	case RKNN_TENSOR_FLOAT32:
		return "FLOAT32";
	case RKNN_TENSOR_FLOAT16:
		return "FLOAT16";
	case RKNN_TENSOR_INT8:
		return "INT8";
	case RKNN_TENSOR_UINT8:
		return "UINT8";
	case RKNN_TENSOR_INT16:
		return "INT16";
	case RKNN_TENSOR_INT32:
		return "INT32";
	default:
		return "其他";
	}
}

static const char *fmt_str(rknn_tensor_format f) {
	switch (f) {
	case RKNN_TENSOR_NCHW:
		return "NCHW";
	case RKNN_TENSOR_NHWC:
		return "NHWC";
	case RKNN_TENSOR_NC1HWC2:
		return "NC1HWC2";
	default:
		return "UNDEFINED";
	}
}

static const char *qnt_str(rknn_tensor_qnt_type q) {
	switch (q) {
	case RKNN_TENSOR_QNT_NONE:
		return "NONE(非量化)";
	case RKNN_TENSOR_QNT_DFP:
		return "DFP(动态定点)";
	case RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC:
		return "AFFINE_ASYMMETRIC(非对称仿射)";
	default:
		return "未知量化类型";
	}
}

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static void dump_attr(const char *tag, rknn_tensor_attr *attr) {
	uint32_t i;

	printf("[rknn] %s: 名称=%s 维度数=%u 形状=[", tag, attr->name, attr->n_dims);
	for (i = 0; i < attr->n_dims; i++)
		printf("%u%s", attr->dims[i], (i + 1 < attr->n_dims) ? "," : "");
	printf("] 格式=%s 类型=%s 元素数=%u 字节数=%u\n", fmt_str(attr->fmt), type_str(attr->type),
	       attr->n_elems, attr->size);
	printf("[rknn] %s: 量化类型=%s zp=%d scale=%f\n", tag, qnt_str(attr->qnt_type), attr->zp,
	       attr->scale);
}

/* ---------- 零拷贝推理路径：rknn_create_mem + rknn_set_io_mem ----------
 * RV1106 上部分模型不接受 rknn_inputs_set（返回 context config invalid），
 * 官方例程（capture_ai）用的就是这条零拷贝路径，这里作为兜底方式再验证一次。
 */
static int run_zero_copy(rknn_context ctx, uint32_t outs) {
	rknn_tensor_attr in_attr;
	rknn_tensor_attr out_attr[8];
	rknn_tensor_mem *in_mem = NULL;
	rknn_tensor_mem *out_mem[8];
	void *gray_buf = NULL;
	uint32_t i;
	int ret, ok = -1;
	double t_start, t_total = 0;

	memset(out_attr, 0, sizeof(out_attr));
	memset(out_mem, 0, sizeof(out_mem));

	printf("[rknn] 尝试零拷贝方式（rknn_create_mem + rknn_set_io_mem）\n");

	memset(&in_attr, 0, sizeof(in_attr));
	in_attr.index = 0;
	ret = rknn_query(ctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &in_attr, sizeof(in_attr));
	if (ret != RKNN_SUCC) {
		printf("[rknn] [错误] 查询 NATIVE 输入属性失败 返回 %d (%s)\n", ret, err_str(ret));
		return -1;
	}
	/* 零拷贝模式要自己声明喂入格式：NHWC + UINT8 */
	in_attr.type = RKNN_TENSOR_UINT8;
	in_attr.fmt = RKNN_TENSOR_NHWC;
	in_mem = rknn_create_mem(ctx, in_attr.size_with_stride);
	if (!in_mem) {
		printf("[rknn] [错误] rknn_create_mem(输入 %u 字节) 失败\n", in_attr.size_with_stride);
		return -1;
	}
	ret = rknn_set_io_mem(ctx, in_mem, &in_attr);
	printf("[rknn] rknn_set_io_mem(输入) 返回 %d (%s)，stride 尺寸 %u 字节\n", ret, err_str(ret),
	       in_attr.size_with_stride);
	if (ret != RKNN_SUCC)
		goto out;

	/* 纯灰图填进 tensor 内存 */
	gray_buf = in_mem->virt_addr;
	memset(gray_buf, 128, in_attr.size_with_stride);

	for (i = 0; i < outs; i++) {
		out_attr[i].index = i;
		ret = rknn_query(ctx, RKNN_QUERY_NATIVE_NHWC_OUTPUT_ATTR, &out_attr[i],
		                 sizeof(out_attr[i]));
		if (ret != RKNN_SUCC) {
			printf("[rknn] [错误] 查询第 %u 个 NATIVE 输出属性失败 返回 %d (%s)\n", i, ret,
			       err_str(ret));
			goto out;
		}
		out_mem[i] = rknn_create_mem(ctx, out_attr[i].size_with_stride);
		if (!out_mem[i]) {
			printf("[rknn] [错误] 为第 %u 个输出创建 mem 失败\n", i);
			goto out;
		}
		ret = rknn_set_io_mem(ctx, out_mem[i], &out_attr[i]);
		if (ret != RKNN_SUCC) {
			printf("[rknn] [错误] rknn_set_io_mem(输出 %u) 返回 %d (%s)\n", i, ret,
			       err_str(ret));
			goto out;
		}
	}
	printf("[rknn] 零拷贝输入/输出内存就绪（%u 个输出）\n", outs);

	t_start = now_ms();
	ret = rknn_run(ctx, NULL);
	printf("[rknn] 零拷贝 rknn_run 返回 %d (%s)，单次推理耗时 %.2f ms\n", ret, err_str(ret),
	       now_ms() - t_start);
	if (ret != RKNN_SUCC)
		goto out;

	/* 输出是 INT8 量化数据，按 zp/scale 反量化为浮点 */
	for (i = 0; i < outs; i++) {
		int8_t *d = (int8_t *)out_mem[i]->virt_addr;
		uint32_t k, n = DUMP_VALUES;
		if (!d)
			continue;
		if (n > out_attr[i].n_elems)
			n = out_attr[i].n_elems;
		printf("[rknn] 输出[%u] 前 %u 个反量化值:", i, n);
		for (k = 0; k < n; k++)
			printf(" %.4f", (float)(d[k] - out_attr[i].zp) * out_attr[i].scale);
		printf("\n");
	}

	printf("[rknn] 连续推理 %d 次统计平均耗时...\n", LOOP_TIMES);
	for (i = 0; i < (uint32_t)LOOP_TIMES; i++) {
		double s = now_ms();
		ret = rknn_run(ctx, NULL);
		if (ret != RKNN_SUCC) {
			printf("[rknn] [错误] 第 %u 次 rknn_run 返回 %d (%s)\n", i + 1, ret,
			       err_str(ret));
			goto out;
		}
		t_total += now_ms() - s;
	}
	printf("[rknn] %d 次推理总耗时 %.2f ms，平均 %.2f ms/次，约 %.1f fps\n", LOOP_TIMES, t_total,
	       t_total / LOOP_TIMES, LOOP_TIMES * 1000.0 / t_total);
	ok = 0;

out:
	for (i = 0; i < outs; i++) {
		if (out_mem[i])
			rknn_destroy_mem(ctx, out_mem[i]);
	}
	if (in_mem)
		rknn_destroy_mem(ctx, in_mem);
	return ok;
}

int main(int argc, char *argv[]) {
	const char *model_path = (argc > 1) ? argv[1] : DEFAULT_MODEL;
	rknn_context ctx = 0;
	FILE *fp;
	long file_size;
	void *model_data = NULL;
	rknn_sdk_version ver;
	rknn_input_output_num io_num;
	rknn_tensor_attr in_attr;
	rknn_tensor_attr out_attr;
	int ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("[rknn] ==== 开始验证 RKNN 文档的板端推理流程 ====\n");

	/* 1. 读模型文件 */
	fp = fopen(model_path, "rb");
	if (!fp) {
		printf("[rknn] [错误] 打开模型 %s 失败：文件不存在或没有读权限\n", model_path);
		return 1;
	}
	fseek(fp, 0, SEEK_END);
	file_size = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	printf("[rknn] 模型文件 %s，大小 %ld 字节\n", model_path, file_size);
	model_data = malloc(file_size);
	if (!model_data) {
		printf("[rknn] [错误] 为模型申请 %ld 字节内存失败（板子只有约 45MB 内存）\n", file_size);
		fclose(fp);
		return 1;
	}
	if (fread(model_data, 1, file_size, fp) != (size_t)file_size) {
		printf("[rknn] [错误] 读取模型内容失败\n");
		free(model_data);
		fclose(fp);
		return 1;
	}
	fclose(fp);

	/* 2. 初始化上下文：这一步最能暴露模型与 runtime 版本是否匹配 */
	ret = rknn_init(&ctx, model_data, (uint32_t)file_size, 0, NULL);
	printf("[rknn] rknn_init 返回 %d (%s)\n", ret, err_str(ret));
	if (ret != RKNN_SUCC) {
		printf("[rknn] [结论] 加载失败：%s\n", err_str(ret));
		printf("[rknn] [结论] 该现象通常是模型转换用的 RKNN-Toolkit2 版本与板端 librknnmrt 版本不一致\n");
		printf("[rknn] [结论] 可用 LD_LIBRARY_PATH 指向同版本 librknnmrt.so 做对照实验\n");
		free(model_data);
		return 0; /* 明确失败但正常退出，不崩溃 */
	}
	free(model_data); /* rknn_init 内部已拷贝模型数据 */
	model_data = NULL;

	/* 3. 查询运行时与驱动版本 */
	memset(&ver, 0, sizeof(ver));
	ret = rknn_query(ctx, RKNN_QUERY_SDK_VERSION, &ver, sizeof(ver));
	if (ret != RKNN_SUCC) {
		printf("[rknn] [错误] 查询 SDK 版本失败 返回 %d (%s)\n", ret, err_str(ret));
	} else {
		printf("[rknn] Runtime API 版本: %s\n", ver.api_version);
		printf("[rknn] NPU 驱动版本: %s\n", ver.drv_version);
	}

	/* 4. 查询输入输出数量与张量属性 */
	memset(&io_num, 0, sizeof(io_num));
	ret = rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num));
	if (ret != RKNN_SUCC) {
		printf("[rknn] [错误] 查询输入输出数量失败 返回 %d (%s)\n", ret, err_str(ret));
		rknn_destroy(ctx);
		return 0;
	}
	printf("[rknn] 模型输入个数=%u 输出个数=%u\n", io_num.n_input, io_num.n_output);

	memset(&in_attr, 0, sizeof(in_attr));
	in_attr.index = 0;
	ret = rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &in_attr, sizeof(in_attr));
	if (ret != RKNN_SUCC) {
		printf("[rknn] [错误] 查询输入属性失败 返回 %d (%s)\n", ret, err_str(ret));
		rknn_destroy(ctx);
		return 0;
	}
	dump_attr("输入张量", &in_attr);

	{
		uint32_t i;
		for (i = 0; i < io_num.n_output && i < 8; i++) {
			memset(&out_attr, 0, sizeof(out_attr));
			out_attr.index = i;
			ret = rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &out_attr, sizeof(out_attr));
			if (ret != RKNN_SUCC) {
				printf("[rknn] [错误] 查询第 %u 个输出属性失败 返回 %d (%s)\n", i, ret,
				       err_str(ret));
				break;
			}
			dump_attr("输出张量", &out_attr);
		}
	}

	/* 5. 填一张纯灰图做推理（尺寸按查到的输入属性） */
	{
		uint32_t in_size = in_attr.n_elems * ((in_attr.type == RKNN_TENSOR_FLOAT32) ? 4 : 1);
		uint32_t outs = io_num.n_output > 8 ? 8 : io_num.n_output;
		/* 量化模型走 UINT8 输入，由 runtime 按 zp/scale 转成 INT8；非量化模型走 FLOAT32 */
		rknn_tensor_type in_type = (in_attr.type == RKNN_TENSOR_FLOAT32) ? RKNN_TENSOR_FLOAT32
		                                                                : RKNN_TENSOR_UINT8;
		rknn_input inputs[1];
		rknn_output outputs[8];
		void *in_buf;
		uint32_t stride_size = in_size;
		double t_start, t_once, t_total = 0;
		int i, in_ok = 0;

		printf("[rknn] 准备纯灰输入：%u 字节，模型张量类型 %s，喂入类型 %s\n", in_size,
		       type_str(in_attr.type), type_str(in_type));
		in_buf = malloc(in_size);
		if (!in_buf) {
			printf("[rknn] [错误] 申请输入缓冲 %u 字节失败\n", in_size);
			rknn_destroy(ctx);
			return 0;
		}
		/* 量化模型填 128（灰度中点），非量化模型填 0.5f */
		if (in_type == RKNN_TENSOR_FLOAT32) {
			float *p = (float *)in_buf;
			uint32_t n;
			for (n = 0; n < in_attr.n_elems; n++)
				p[n] = 0.5f;
		} else {
			memset(in_buf, 128, in_size);
		}

		memset(inputs, 0, sizeof(inputs));
		inputs[0].index = 0;
		inputs[0].buf = in_buf;
		inputs[0].size = in_size;
		inputs[0].pass_through = 0;
		inputs[0].type = in_type;
		inputs[0].fmt = in_attr.fmt;

		ret = rknn_inputs_set(ctx, 1, inputs);
		printf("[rknn] rknn_inputs_set(常规 UINT8/NHWC 非直通) 返回 %d (%s)\n", ret, err_str(ret));
		if (ret != RKNN_SUCC) {
			/* 有的量化模型只接受 NATIVE 属性 + 直通方式喂数据，这里再试一次
			   并把 NATIVE 查询的 stride 尺寸打出来，便于定位问题 */
			rknn_tensor_attr native_attr;
			memset(&native_attr, 0, sizeof(native_attr));
			native_attr.index = 0;
			ret = rknn_query(ctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &native_attr, sizeof(native_attr));
			printf("[rknn] 查询 NATIVE 输入属性 返回 %d (%s)，size_with_stride=%u w_stride=%u\n",
			       ret, err_str(ret), native_attr.size_with_stride, native_attr.w_stride);
			if (ret == RKNN_SUCC && native_attr.size_with_stride > in_size) {
				uint8_t *big = realloc(in_buf, native_attr.size_with_stride);
				if (big) {
					in_buf = big;
					memset(in_buf, 128, native_attr.size_with_stride);
					stride_size = native_attr.size_with_stride;
				}
			}
			inputs[0].buf = in_buf;
			inputs[0].size = stride_size;
			inputs[0].type = (in_type == RKNN_TENSOR_FLOAT32) ? RKNN_TENSOR_FLOAT32
			                                                  : RKNN_TENSOR_INT8;
			inputs[0].pass_through = 1;
			ret = rknn_inputs_set(ctx, 1, inputs);
			printf("[rknn] rknn_inputs_set(直通 pass_through=1) 返回 %d (%s)\n", ret,
			       err_str(ret));
		}
		if (ret == RKNN_SUCC)
			in_ok = 1;

		if (!in_ok) {
			printf("[rknn] [结论] rknn_inputs_set 两种方式都失败（错误码 %d：%s）\n", ret,
			       err_str(ret));
			free(in_buf);
			in_buf = NULL;
			if (run_zero_copy(ctx, outs) != 0)
				printf("[rknn] [结论] 零拷贝方式同样失败，无法完成推理\n");
			rknn_destroy(ctx);
			printf("[rknn] rknn_destroy 完成，验证结束\n");
			return 0;
		}

		/* 单次推理，打印耗时与前若干个输出值 */
		t_start = now_ms();
		ret = rknn_run(ctx, NULL);
		if (ret != RKNN_SUCC) {
			printf("[rknn] [错误] rknn_run 返回 %d (%s)\n", ret, err_str(ret));
			free(in_buf);
			rknn_destroy(ctx);
			return 0;
		}
		memset(outputs, 0, sizeof(outputs));
		for (i = 0; i < (int)outs; i++) {
			outputs[i].index = i;
			outputs[i].want_float = 1;
		}
		ret = rknn_outputs_get(ctx, outs, outputs, NULL);
		t_once = now_ms() - t_start;
		printf("[rknn] rknn_outputs_get 返回 %d (%s)，单次推理耗时 %.2f ms\n", ret, err_str(ret),
		       t_once);
		if (ret == RKNN_SUCC) {
			for (i = 0; i < (int)outs; i++) {
				float *d = (float *)outputs[i].buf;
				int k, n = DUMP_VALUES;
				if (!d)
					continue;
				if ((uint32_t)n > outputs[i].size / sizeof(float))
					n = outputs[i].size / sizeof(float);
				printf("[rknn] 输出[%d] 前 %d 个值:", i, n);
				for (k = 0; k < n; k++)
					printf(" %.4f", d[k]);
				printf("\n");
			}
			rknn_outputs_release(ctx, outs, outputs);
		}

		/* 6. 连续跑 20 次，统计平均耗时 */
		printf("[rknn] 连续推理 %d 次统计平均耗时...\n", LOOP_TIMES);
		for (i = 0; i < LOOP_TIMES; i++) {
			double s = now_ms();
			ret = rknn_run(ctx, NULL);
			if (ret != RKNN_SUCC) {
				printf("[rknn] [错误] 第 %d 次 rknn_run 返回 %d (%s)\n", i + 1, ret,
				       err_str(ret));
				break;
			}
			memset(outputs, 0, sizeof(outputs));
			for (uint32_t j = 0; j < outs; j++) {
				outputs[j].index = j;
				outputs[j].want_float = 0; /* 这里只测速度，不做 float 转换 */
			}
			ret = rknn_outputs_get(ctx, outs, outputs, NULL);
			if (ret == RKNN_SUCC)
				rknn_outputs_release(ctx, outs, outputs);
			t_total += now_ms() - s;
		}
		printf("[rknn] %d 次推理总耗时 %.2f ms，平均 %.2f ms/次，约 %.1f fps\n", LOOP_TIMES,
		       t_total, t_total / LOOP_TIMES, LOOP_TIMES * 1000.0 / t_total);
		free(in_buf);
	}

	rknn_destroy(ctx);
	printf("[rknn] rknn_destroy 完成，验证结束\n");
	return 0;
}
