/* SPDX-License-Identifier: MIT */
/*
 * Canon G2810 / G2010 series (CID:CA_BJR520_IJP) 的 IVEC 命令流。
 *
 * 重要：以下序列逐字节对照 Canon 官方 Windows MP Drivers v1.04
 * 在 FILE: 端口抓取的真实打印流（详见 docs/DESIGN.md）实现。
 *
 * 真实驱动流程（不是 IVEC V2 的 SetConfiguration + SendData 封装）：
 *   [4B 0x00] PowerOn(device, ModeA)
 *   [5B 0x00] StartJob(bidi=0, CDATA 字段, host_environment=windows)
 *   GetCapability(device) / GetCapability(print) / GetStatus(device)
 *   SetJobConfiguration(datetime)
 *   VendorCmd(ModeShift, ijmode=1)
 *   ---- 裸 BJRaster3 (BJR520) 数据流，无 SendData XML 包装 ----
 *   EndJob
 *
 * 因此 ivec_write_config / ivec_write_page_header 为空操作，
 * 页数据由调用方在 ivec_write_job_start 之后直接写 USB bulk OUT。
 */
#include "ivec.h"
#include <stdio.h>
#include <string.h>

#define NS_IVEC "xmlns:ivec=\"http://www.canon.com/ns/cmd/2008/07/common/\""
#define NS_VCN  "xmlns:vcn=\"http://www.canon.com/ns/cmd/2008/07/canon/\""
#define XML_HDR "<?xml version=\"1.0\" encoding=\"utf-8\" ?>"
#define JOB_ID  "00000001"

static int emit(ivec_sink_t sink, void *ctx, const char *s)
{
    return sink(ctx, (const uint8_t *)s, strlen(s)) == 0 ? 0 : -1;
}

static int emit_zeros(ivec_sink_t sink, void *ctx, size_t n)
{
    static const uint8_t zeros[8] = {0};
    return sink(ctx, zeros, n) == 0 ? 0 : -1;
}

int ivec_write_job_start(ivec_sink_t sink, void *ctx, const char *ts, const char *host_env)
{
    (void)host_env;   /* Canon Windows 驱动实测为 windows，保持一致 */
    if (!ts || strlen(ts) != 14) ts = "20260101000000";

    char buf[1024];
    int n;

    /* 1) 4 字节 0x00 + PowerOn(device, ModeA) */
    if (emit_zeros(sink, ctx, 4) != 0) return -1;
    if (emit(sink, ctx,
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>PowerOn</ivec:operation>"
        "<ivec:param_set servicetype=\"device\"><ivec:poweronmode>ModeA</ivec:poweronmode>"
        "</ivec:param_set></ivec:contents></cmd>") != 0) return -1;

    /* 2) 5 字节 0x00 + StartJob */
    if (emit_zeros(sink, ctx, 5) != 0) return -1;
    if (emit(sink, ctx,
        XML_HDR "<cmd " NS_IVEC " " NS_VCN "><ivec:contents><ivec:operation>StartJob</ivec:operation>"
        "<ivec:param_set servicetype=\"print\"><ivec:jobID>" JOB_ID "</ivec:jobID>"
        "<ivec:bidi>0</ivec:bidi>"
        "<ivec:jobname><![CDATA[g2810-ipprint-bridge]]></ivec:jobname>"
        "<ivec:username><![CDATA[user]]></ivec:username>"
        "<ivec:computername><![CDATA[esp32s3]]></ivec:computername>"
        "<ivec:job_description><![CDATA[g2810-ipprint-bridge]]></ivec:job_description>"
        "<vcn:host_environment>windows</vcn:host_environment>"
        "</ivec:param_set></ivec:contents></cmd>") != 0) return -1;

    /* 3) GetCapability(device/print) + GetStatus(device) */
    if (emit(sink, ctx,
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>GetCapability</ivec:operation>"
        "<ivec:param_set servicetype=\"device\"></ivec:param_set></ivec:contents></cmd>"
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>GetCapability</ivec:operation>"
        "<ivec:param_set servicetype=\"print\"></ivec:param_set></ivec:contents></cmd>"
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>GetStatus</ivec:operation>"
        "<ivec:param_set servicetype=\"device\"></ivec:param_set></ivec:contents></cmd>") != 0) return -1;

    /* 4) SetJobConfiguration(datetime) */
    n = snprintf(buf, sizeof(buf),
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>SetJobConfiguration</ivec:operation>"
        "<ivec:param_set servicetype=\"print\"><ivec:jobID>" JOB_ID "</ivec:jobID>"
        "<ivec:datetime>%s</ivec:datetime></ivec:param_set></ivec:contents></cmd>", ts);
    if (n < 0 || (size_t)n >= sizeof(buf)) return -1;
    if (sink(ctx, (const uint8_t *)buf, (size_t)n) != 0) return -1;

    /* 5) VendorCmd: ModeShift ijmode=1 —— 此后直接跟裸 BJRaster3 数据流 */
    if (emit(sink, ctx,
        XML_HDR "<cmd " NS_IVEC " " NS_VCN "><ivec:contents><ivec:operation>VendorCmd</ivec:operation>"
        "<ivec:param_set servicetype=\"print\"><vcn:ijoperation>ModeShift</vcn:ijoperation>"
        "<vcn:ijmode>1</vcn:ijmode><ivec:jobID>" JOB_ID "</ivec:jobID>"
        "</ivec:param_set></ivec:contents></cmd>") != 0) return -1;

    return 0;
}

/* G2810/G2010 在 ModeShift 后直接接收裸 BJRaster3，不发送 SetConfiguration/SendData XML */
int ivec_write_config(ivec_sink_t sink, void *ctx, const ivec_page_cfg_t *cfg)
{
    (void)sink; (void)ctx; (void)cfg;
    return 0;
}

int ivec_write_page_header(ivec_sink_t sink, void *ctx, bool more_pages, size_t raster_bytes)
{
    (void)sink; (void)ctx; (void)more_pages; (void)raster_bytes;
    return 0;
}

int ivec_write_job_end(ivec_sink_t sink, void *ctx)
{
    return emit(sink, ctx,
        XML_HDR "<cmd " NS_IVEC "><ivec:contents><ivec:operation>EndJob</ivec:operation>"
        "<ivec:param_set servicetype=\"print\"><ivec:jobID>" JOB_ID "</ivec:jobID>"
        "</ivec:param_set></ivec:contents></cmd>");
}
