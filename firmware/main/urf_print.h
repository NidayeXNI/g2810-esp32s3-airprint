/* SPDX-License-Identifier: MIT */
/*
 * Apple Raster (URF / image/urf) 流式解码 + G2810 BJRaster3 (BJR520) 编码。
 *
 * AirPrint 客户端（iOS / macOS）在打印机只声明 image/urf 时，会自己把文档
 * 栅格化成 URF 再发来。URF 结构（与 OpenPrinting CUPS 写端及 printa-ble
 * 用 iPhone 实测样本核对）：
 *   文件头 12B: "UNIRAST\0" + u32 BE page_count（0xFFFFFFFF/0 视为未知/1）
 *   每页 32B 页头: bpp u8 | colorspace u8 | duplex u8 | quality u8 |
 *                  media_type u8 | media_pos u8 | 6B 保留 |
 *                  width u32 BE | height u32 BE | dpi u32 BE | 8B 保留
 *   行数据: u8 repeat（该行再重复 repeat 次）,
 *           随后若干 run 直到覆盖 width 个像素：
 *             c < 128  : 下一像素重复 c+1 次
 *             c == 128 : 行结束，剩余像素为白色
 *             c > 128  : 257-c 个字面像素
 *   bpp=8 为灰度（0 黑 255 白），bpp=24 为 RGB 字节序。
 *
 * 版面与手机控制端一致：Prologue 固定为 600dpi A4 纵向（官方强校验），
 * 内容按 contain 等比缩放居中到 4800×5888，顶部补 240 行 0x80 空白块，
 * 总数据行 DATA_H=6128，尾部 Epilogue。单色/彩色分别沿用真机标定参数。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ivec.h"

/* 读取 HTTP 文档体：返回 >0 实际读到的字节数；0 = 正常结束；-1 = 读错误 */
typedef int (*urf_read_fn)(void *ctx, uint8_t *buf, size_t cap);

typedef enum {
    URF_OK = 0,
    URF_ERR_NOT_URF,   /* 魔数不符、位深/尺寸不支持 */
    URF_ERR_IO,        /* 读取 URF 流失败 */
    URF_ERR_USB,       /* 写 USB（ivec_sink）失败 */
    URF_ERR_CANCELED,  /* 客户端取消或在流中请求中止 */
    URF_ERR_NOMEM,     /* 工作缓冲分配失败 */
} urf_result_t;

/* 流式解码并逐页打印：每页组成一个完整 IVEC 作业（StartJob→BJRaster3→EndJob）。
 * force_mono=true 强制走单色链路（print-color-mode=monochrome）；
 * bpp=8 的灰度页即使彩色模式也走单色链路（K 通道）。 */
urf_result_t urf_print_stream(urf_read_fn rd, void *ctx, ivec_sink_t sink, void *sink_ctx,
                              bool force_mono, volatile bool *cancel);

const char *urf_result_str(urf_result_t r);
