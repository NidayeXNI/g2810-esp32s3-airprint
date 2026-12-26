/* SPDX-License-Identifier: MIT */
/*
 * Canon G2810 (G2010 series, CID:CA_BJR520_IJP) IVEC 作业封装。
 *
 * 与 G2030/G3010 (CA_IVEC1TYPE4_IJP) 的关键差异：
 *   - 页数据不是 PWG Raster (RaS2)，而是 BJRaster3 / BJR520 ESC/P 位平面流；
 *   - SendData 的 <ivec:format> 必须为 RAW，而不是 PWGRaster；
 *   - BJRaster3 的 ESC(P / ESC(t / ESC(L prologue 由手机端生成，固件仅做 IVEC 封装与透传。
 *
 * XML 命令字节布局（空格、命名空间、元素顺序）沿用 Canon 官方驱动格式，
 * 打印机对此挑剔；本固件用逐段写回调直接流式送到 USB bulk OUT，不使用 FILE*。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*ivec_sink_t)(void *ctx, const uint8_t *data, size_t len);

typedef struct {
    const char *papersize;   /* PWG 自描述名，如 iso_a4_210x297mm */
    const char *papertype;   /* stationery / photographic / custom-media-type-canon-N */
    bool borderless;
    bool monochrome;
    bool duplex;
    const char *quality;     /* NULL = 交给打印机默认 */
} ivec_page_cfg_t;

/* StartJob + SetJobConfiguration(datetime)。
 * 编译宏 IVEC_G2010_CLOCK_JOB=1 时先发 V1 时钟作业（ModeShift + BJL SetTime），
 * 再发正式打印作业的短 StartJob；默认 0 走 V2 直连，便于真机按固件版本择优切换。 */
int ivec_write_job_start(ivec_sink_t sink, void *ctx, const char *timestamp14, const char *host_env);
int ivec_write_config(ivec_sink_t sink, void *ctx, const ivec_page_cfg_t *cfg);
/* 每页：VendorCmd SetPageConfiguration + SendData(format=RAW, datasize=N)；
 * 随后调用方写 N 字节 BJRaster3 (BJR520) 数据流 */
int ivec_write_page_header(ivec_sink_t sink, void *ctx, bool more_pages, size_t raster_bytes);
int ivec_write_job_end(ivec_sink_t sink, void *ctx);
