/* SPDX-License-Identifier: MIT */
/*
 * URF (Apple Raster) → BJRaster3 (BJR520) 流式打印。
 * 算法与 console/index.html 的 encodeSource /
 * rgbRowToBjr / rgbRowToPlanar / bjr520Block / packBitsRow 保持一致：
 *   - 版面：4800×5888 contain 居中 + 顶部 240 行补白（总 DATA_H=6128）
 *   - 单色：3600B/行（K+C+M+Y 合并位平面），4×4 Bayer 抖动，整行取反
 *   - 彩色：每 8 行分 4 个 ESC(F 块 C/M/Y/K；C/M 2bpp 3 级，Y/K 1bpp，
 *           默认「清冷」色调参数 cGain=1.06 mGain=0.97 yGain=0.90 yThr=0.56；
 *           彩色明亮化：墨量 gamma 1.16、K 只承担 70% 灰成分（与控制台一致）
 * 数据全部流式处理，不整页缓存；工作缓冲优先放 PSRAM。
 */
#include "urf_print.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <math.h>

static const char *TAG = "urf_print";

#define PAGE_W        4800
#define DATA_H        6128
#define TOP_MARGIN    240
#define CONTENT_H     (DATA_H - TOP_MARGIN)      /* 5888 */
#define MAX_SRC_W     5200
#define MAX_SRC_H     20000
#define ROW_BYTES     3600                       /* 单色整行：K 600 + C 1200 + M 1200 + Y 600 */
#define PLANE_C_BYTES 1200
#define PLANE_M_BYTES 1200
#define PLANE_Y_BYTES 600
#define PLANE_K_BYTES 600
#define POOL_BYTES    (8 * ROW_BYTES)            /* 28800：单色 8 行 或 彩色 C/M/Y/K 各 8 行 */
#define BLK_CAP       32768                      /* 单色最坏 8×3630 ≈ 29KB */
#define LINE_CAP      (MAX_SRC_W * 3)

/* 自动裁白边放大：仅当页面内容框宽、高都只占 URF 页面的中间区间时启用，
 * 典型是 iOS 按实际大小放在 A4 上的 A5/小页文档（如 60%w × 56%h），
 * 正常 A4 文档（内容约占 79~90%×80~90%）同样触发，使其恢复接近原始 A4 比例；
 * 只有半截内容的末页（高 <38%）与几乎满版/满幅图片（>92%）不触发。 */
#define AUTOFIT_MIN_W   30
#define AUTOFIT_MAX_W   92
#define AUTOFIT_MIN_H   38
#define AUTOFIT_MAX_H   92
/* 放大倍率：相对内容包围盒源像素 1.2 倍（此前铺满 96% 约 1.43 倍，偏大）；
 * 若 1.2 倍会超出可打印区 96%，则按比例收缩到不超过该上限。 */
#define AUTOFIT_SCALE   120
#define AUTOFIT_FILL    96                       /* 可打印区上限 96%，四周至少留 2% */
/* 垂直微调：在居中的基础上再向纸顶方向上提 260 输出行（600dpi，约 11mm，
 * 相当于 1.2 倍排版下约两行正文的高度）。 */
#define AUTOFIT_RAISE   260
#define URF_SPOOL_CAP   (4u * 1024u * 1024u)     /* 整份文档 PSRAM 缓存上限，超限退回流式 */
#define URF_MAX_PAGES   16

/* 彩色明亮化（与控制台 index.html 的 COLOR_BRIGHT_GAMMA / COLOR_K_RATIO 一致）：
 * ① 墨量色调曲线 t' = 255*(t/255)^1.16：中间调墨量变少→画面更亮，纯黑/饱和处(255)不变；
 * ② K 只承担 70% 灰成分（原 100%），其余由 CMY 补，减少黑墨抖动堆叠导致的偏暗发闷。
 * v5 起由 1.10/78% 上调一档（用户反馈仍偏暗、要求“再亮一点”）。 */
#define COLOR_BRIGHT_GAMMA 1.16f
#define COLOR_K_RATIO      70

/* 与 bjr520Prologue(mono) / bjr520Prologue(false) 逐字节一致（由前端 JS 生成） */
static const uint8_t BJR_PROLOGUE_MONO[204] = {
    0x1b, 0x5b, 0x4b, 0x02, 0x00, 0x00, 0x0f, 0x1b, 0x28, 0x54, 0x03, 0x00, 0x03, 0x04, 0x04, 0x1b,
    0x28, 0x62, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x63, 0x03, 0x00, 0x31, 0x00, 0x02, 0x1b, 0x28, 0x64,
    0x04, 0x00, 0x02, 0x58, 0x02, 0x58, 0x1b, 0x28, 0x74, 0x18, 0x00, 0x80, 0x80, 0x01, 0x01, 0x00,
    0x02, 0x02, 0x00, 0x03, 0x02, 0x00, 0x03, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x1b, 0x28, 0x70, 0x2e, 0x00, 0x02, 0xab, 0x00, 0x00, 0x01, 0xe0, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x02, 0x58, 0x00, 0x00, 0x00, 0x50, 0x00, 0x00, 0x00, 0x46, 0x00, 0x00,
    0x12, 0xc0, 0x00, 0x00, 0x1a, 0xab, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x13, 0x61, 0x00, 0x00, 0x1b, 0x68, 0x1b, 0x28, 0x50, 0x09, 0x00, 0x00, 0x03, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0xff, 0x1b, 0x28, 0x6c, 0x03, 0x00, 0x34, 0x00, 0x00, 0x1b, 0x28, 0x76, 0x01,
    0x00, 0x00, 0x1b, 0x28, 0x77, 0x01, 0x00, 0x00, 0x1b, 0x28, 0x43, 0x01, 0x00, 0x01, 0x1b, 0x28,
    0x71, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x79, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x1b, 0x28, 0x62,
    0x01, 0x00, 0x01, 0x1b, 0x28, 0x49, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x4a, 0x01, 0x00, 0x08, 0x1b,
    0x28, 0x65, 0x02, 0x00, 0x00, 0x4d, 0x1b, 0x28, 0x4c, 0x01, 0x00, 0x4b,
};

static const uint8_t BJR_PROLOGUE_COLOR[200] = {
    0x1b, 0x5b, 0x4b, 0x02, 0x00, 0x00, 0x0f, 0x1b, 0x28, 0x54, 0x03, 0x00, 0x03, 0x04, 0x04, 0x1b,
    0x28, 0x62, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x63, 0x03, 0x00, 0x30, 0x00, 0x02, 0x1b, 0x28, 0x64,
    0x04, 0x00, 0x02, 0x58, 0x02, 0x58, 0x1b, 0x28, 0x74, 0x18, 0x00, 0x80, 0x80, 0x01, 0x01, 0x00,
    0x02, 0x02, 0x00, 0x03, 0x02, 0x00, 0x03, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x1b, 0x28, 0x70, 0x2e, 0x00, 0x02, 0xab, 0x00, 0x00, 0x01, 0xe0, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x02, 0x58, 0x00, 0x00, 0x00, 0x50, 0x00, 0x00, 0x00, 0x46, 0x00, 0x00,
    0x12, 0xc0, 0x00, 0x00, 0x1a, 0xab, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x13, 0x61, 0x00, 0x00, 0x1b, 0x68, 0x1b, 0x28, 0x50, 0x09, 0x00, 0x00, 0x03, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0xff, 0x1b, 0x28, 0x6c, 0x03, 0x00, 0x34, 0x00, 0x00, 0x1b, 0x28, 0x76, 0x01,
    0x00, 0x00, 0x1b, 0x28, 0x77, 0x01, 0x00, 0x00, 0x1b, 0x28, 0x43, 0x01, 0x00, 0x00, 0x1b, 0x28,
    0x71, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x79, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x1b, 0x28, 0x62,
    0x01, 0x00, 0x01, 0x1b, 0x28, 0x49, 0x01, 0x00, 0x01, 0x1b, 0x28, 0x4a, 0x01, 0x00, 0x08, 0x1b,
    0x28, 0x4c, 0x04, 0x00, 0x43, 0x4d, 0x59, 0x4b,
};

static const uint8_t BJR_EPILOGUE[16] = {
    0x1b, 0x28, 0x65, 0x02, 0x00, 0x00, 0x01, 0x0c, 0x1b, 0x28, 0x62, 0x01, 0x00, 0x00, 0x1b, 0x40,
};

/* bjr520Block(blank8)：ESC(F + len=8 + 8 个 0x80（全空白行） */
static const uint8_t BLANK_BLOCK[13] = {
    0x1b, 0x28, 0x46, 0x08, 0x00, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
};

static const uint8_t BAYER4[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

/* 由 Bayer 值 b（0..15）预计算的整数阈值，避免逐像素浮点：
 *   d = (b - 7.5)/16
 *   thr = round((d + 0.5) * 255)，lo = thr >> 1，hi = 128 + lo
 *   32*k + 510*b >= 7905      ⇔ k/255 + d >= 0.5    （K 墨 / 单色预置位）
 *   160*dy + 2550*b >= 41973  ⇔ dy/255 + d >= 0.56  （Y 墨，清冷档 yThr=0.56） */
static uint8_t s_lo[16], s_hi[16], s_kthr[16], s_ythr[16];
static uint8_t s_bright[256];      /* 彩色墨量明亮化曲线：输入 0..255 → 压浅后的墨量 */
static bool s_tables_ready;

static void init_tables(void)
{
    if (s_tables_ready) return;
    for (int b = 0; b < 16; b++) {
        int thr = (255 * (2 * b + 1) + 16) / 32;
        int lo = thr >> 1;
        s_lo[b] = (uint8_t)lo;
        s_hi[b] = (uint8_t)(128 + lo);
        int knum = 7905 - 510 * b;
        s_kthr[b] = (uint8_t)(knum <= 0 ? 0 : (knum + 31) / 32);
        int ynum = 41973 - 2550 * b;
        s_ythr[b] = (uint8_t)(ynum <= 0 ? 0 : (ynum + 159) / 160);
    }
    for (int i = 0; i < 256; i++) {
        int v = (int)(255.0f * powf((float)i / 255.0f, COLOR_BRIGHT_GAMMA) + 0.5f);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        s_bright[i] = (uint8_t)v;
    }
    s_bright[0] = 0;
    s_bright[255] = 255;
    s_tables_ready = true;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void *ps_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
    return p;
}

/* ---------------- 带缓冲的 URF 字节流 ---------------- */
typedef struct {
    urf_read_fn rd;
    void *rdctx;
    uint8_t buf[1024];
    int pos, len;
    bool eof;
    volatile bool *cancel;
    bool canceled;
} bsr_t;

static int bs_fill(bsr_t *s)
{
    if (s->pos < s->len) return 1;
    if (s->eof) return 0;
    if (s->cancel && *s->cancel) { s->canceled = true; return -1; }
    int n = s->rd(s->rdctx, s->buf, sizeof(s->buf));
    if (n < 0) return -1;
    if (n == 0) { s->eof = true; return 0; }
    s->pos = 0;
    s->len = n;
    return 1;
}

/* 返回 0 成功；1 = 一个字节未读就正常 EOF；-1 = 截断/错误/取消 */
static int bs_read(bsr_t *s, uint8_t *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int r = bs_fill(s);
        if (r == 0) return got == 0 ? 1 : -1;
        if (r < 0) return -1;
        int avail = s->len - s->pos;
        int take = (avail < (int)(n - got)) ? avail : (int)(n - got);
        memcpy(out + got, s->buf + s->pos, (size_t)take);
        s->pos += take;
        got += (size_t)take;
    }
    return 0;
}

static int bs_u8(bsr_t *s)
{
    uint8_t v;
    return bs_read(s, &v, 1) == 0 ? (int)v : -1;
}

/* ---------------- 解码/编码上下文 ---------------- */
typedef struct { int x0, x1, y0, y1; } bbox_t;

typedef struct {
    bsr_t bs;
    uint8_t *linebuf;      /* LINE_CAP：当前解码出的源行（紧凑像素） */
    uint16_t *xmap;        /* PAGE_W：输出 x → 源 x（0xFFFF = 空白） */
    uint8_t *pool;         /* POOL_BYTES：8 行位平面/灰度行工作区 */
    uint8_t *blk;          /* BLK_CAP：ESC(F 块输出 */
    ivec_sink_t sink;
    void *sink_ctx;
    int bpp, px_bytes;
    uint32_t srcW, srcH;
    int cur_sy, repeat_left;
    /* 非白内容包围盒（URF 源像素坐标），用于诊断与自动裁边放大 */
    bool track;
    bool r_has;
    int row_x0, row_x1;
    int bb_x0, bb_x1, bb_y0, bb_y1;
} urf_ctx_t;

static void bbox_reset(urf_ctx_t *c)
{
    c->r_has = false;
    c->bb_x0 = (int)c->srcW;
    c->bb_x1 = -1;
    c->bb_y0 = -1;
    c->bb_y1 = -1;
}

/* 解一行 URF run 编码（不含行首 repeat 字节） */
static int decode_line(urf_ctx_t *c)
{
    const int W = (int)c->srcW, pb = c->px_bytes;
    uint8_t *row = c->linebuf;
    int x = 0;
    while (x < W) {
        int code = bs_u8(&c->bs);
        if (code < 0) return -1;
        if (code == 128) {                      /* 行结束，剩余填白（255） */
            memset(row + (size_t)x * pb, 0xFF, (size_t)(W - x) * (size_t)pb);
            break;
        } else if (code < 128) {                /* 重复 1 个像素 code+1 次 */
            int cnt = code + 1;
            if (x + cnt > W) return -1;
            uint8_t px[3];
            if (bs_read(&c->bs, px, (size_t)pb) != 0) return -1;
            for (int i = 0; i < cnt; i++) memcpy(row + (size_t)(x + i) * pb, px, (size_t)pb);
            x += cnt;
        } else {                                /* 字面量 257-code 个像素 */
            int cnt = 257 - code;
            if (x + cnt > W) return -1;
            if (bs_read(&c->bs, row + (size_t)x * pb, (size_t)cnt * (size_t)pb) != 0) return -1;
            x += cnt;
        }
    }
    /* 当前行非白范围（扫描遍或流式诊断时统计；输出遍关闭以免多扫一遍） */
    c->r_has = false;
    if (!c->track) return 0;
    for (int i = 0; i < W; i++) {
        const uint8_t *p = row + (size_t)i * pb;
        bool ink = (pb == 1) ? (p[0] < 250) : (p[0] < 245 || p[1] < 245 || p[2] < 245);
        if (ink) {
            if (!c->r_has) { c->r_has = true; c->row_x0 = i; }
            c->row_x1 = i;
        }
    }
    return 0;
}

/* 顺序解码源行直到 cur_sy == target（target 单调不减） */
static int fetch_row(urf_ctx_t *c, int target)
{
    while (c->cur_sy < target) {
        if (c->repeat_left > 0) {
            c->repeat_left--;
            c->cur_sy++;
            if (c->r_has) {
                if (c->bb_y0 < 0) c->bb_y0 = c->cur_sy;
                c->bb_y1 = c->cur_sy;
            }
            continue;
        }
        int r = bs_u8(&c->bs);
        if (r < 0) return -1;
        if (decode_line(c) != 0) return -1;
        c->cur_sy++;
        if (c->r_has) {
            if (c->bb_y0 < 0) c->bb_y0 = c->cur_sy;
            c->bb_y1 = c->cur_sy;
            if (c->row_x0 < c->bb_x0) c->bb_x0 = c->row_x0;
            if (c->row_x1 > c->bb_x1) c->bb_x1 = c->row_x1;
        }
        int left = (int)c->srcH - 1 - c->cur_sy;
        if (left < 0) left = 0;
        if (r > left) r = left;
        c->repeat_left = r;
    }
    return 0;
}

/* PackBits 打包 8 行并加 ESC(F 头；rows[i]==NULL 或全 0 行只发 0x80。
 * 返回写入 out 的总字节数，越界返回 -1 */
static int pack_block(uint8_t *out, const uint8_t *const rows[8], size_t rowlen)
{
    size_t p = 5;
    for (int r = 0; r < 8; r++) {
        const uint8_t *line = rows[r];
        if (line) {
            bool blank = true;
            for (size_t k = 0; k < rowlen; k++) if (line[k]) { blank = false; break; }
            if (!blank) {
                size_t i = 0;
                while (i < rowlen) {
                    size_t run = 1;
                    while (i + run < rowlen && run < 128 && line[i + run] == line[i]) run++;
                    if (run >= 3) {
                        if (p + 2 > BLK_CAP) return -1;
                        out[p++] = (uint8_t)(257 - run);
                        out[p++] = line[i];
                        i += run;
                    } else {
                        size_t start = i, lit = 0;
                        while (i < rowlen && lit < 128) {
                            if (i + 2 < rowlen && line[i] == line[i + 1] && line[i] == line[i + 2]) break;
                            i++; lit++;
                        }
                        if (lit == 0) { i++; lit = 1; }
                        if (p + 1 + lit > BLK_CAP) return -1;
                        out[p++] = (uint8_t)(lit - 1);
                        memcpy(out + p, line + start, lit);
                        p += lit;
                    }
                }
            }
        }
        if (p + 1 > BLK_CAP) return -1;
        out[p++] = 0x80;
    }
    size_t len = p - 5;
    out[0] = 0x1b; out[1] = 0x28; out[2] = 0x46;
    out[3] = (uint8_t)(len & 0xff);
    out[4] = (uint8_t)((len >> 8) & 0xff);
    return (int)p;
}

/* 单色一行：与 rgbRowToBjr(row, true, y) 一致（最终位平面 1=喷墨） */
static void encode_mono_row(urf_ctx_t *c, int y, const uint8_t *src, uint8_t *out)
{
    memset(out, 0, ROW_BYTES);
    const int bbase = (y & 3) * 4;
    for (int x = 0; x < PAGE_W; x++) {
        uint16_t sx = c->xmap[x];
        if (sx == 0xFFFF) {
            /* 版面补白区按纯白处理：取反后为 0 = 不喷墨（漏了这一步会变成黑竖带） */
            out[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
            continue;
        }
        int gray;
        if (c->px_bytes == 1) {
            gray = src[sx];
        } else {
            const uint8_t *p = src + (size_t)sx * 3;
            gray = (2126 * p[0] + 7152 * p[1] + 722 * p[2] + 5000) / 10000;
        }
        int b = BAYER4[bbase + (x & 3)];
        if (gray >= s_kthr[b]) out[x >> 3] |= (uint8_t)(0x80 >> (x & 7));   /* 浅色预先置 1，稍后整体取反 */
    }
    for (int i = 0; i < ROW_BYTES; i++) out[i] = (uint8_t)(~out[i]);
}

/* 彩色一行：与 rgbRowToPlanar(row, y) 一致（清冷档参数 + 明亮化：gamma 1.16、K 70%） */
static void encode_color_row(urf_ctx_t *c, int y, const uint8_t *src,
                             uint8_t *C, uint8_t *M, uint8_t *Y, uint8_t *K)
{
    memset(C, 0, PLANE_C_BYTES);
    memset(M, 0, PLANE_M_BYTES);
    memset(Y, 0, PLANE_Y_BYTES);
    memset(K, 0, PLANE_K_BYTES);
    const int bbase = (y & 3) * 4;
    for (int x = 0; x < PAGE_W; x++) {
        uint16_t sx = c->xmap[x];
        if (sx == 0xFFFF) continue;
        int R, G, B;
        if (c->px_bytes == 1) {
            R = G = B = src[sx];
        } else {
            const uint8_t *p = src + (size_t)sx * 3;
            R = p[0]; G = p[1]; B = p[2];
        }
        /* ① 明亮化曲线作用于墨量；② K 只承担 70% 灰成分（原 100%），其余留给 CMY */
        int c0 = s_bright[255 - R], m0 = s_bright[255 - G], y0 = s_bright[255 - B];
        int kfull = c0 < m0 ? c0 : m0;
        if (y0 < kfull) kfull = y0;
        int k = (kfull * COLOR_K_RATIO + 50) / 100;
        int cc = (c0 * 106 + 50) / 100; if (cc > 255) cc = 255;   /* cGain 1.06 */
        int mm = (m0 * 97 + 50) / 100;                            /* mGain 0.97 */
        int yy = (y0 * 90 + 50) / 100;                            /* yGain 0.90 */
        int b = BAYER4[bbase + (x & 3)];
        int shift = 6 - ((x & 3) * 2);
        if (k >= s_kthr[b]) K[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
        int dc = cc - k;
        if (dc > 0) {
            int q = dc > s_hi[b] ? 2 : (dc > s_lo[b] ? 1 : 0);
            if (q) C[x >> 2] |= (uint8_t)(q << shift);
        }
        int dm = mm - k;
        if (dm > 0) {
            int q = dm > s_hi[b] ? 2 : (dm > s_lo[b] ? 1 : 0);
            if (q) M[x >> 2] |= (uint8_t)(q << shift);
        }
        if (yy > k && (yy - k) >= s_ythr[b]) Y[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
    }
}

static void make_timestamp(char out[15])
{
    time_t now = time(NULL);
    if (now < 1700000000) { strcpy(out, "20260101000000"); return; }
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(out, 15, "%Y%m%d%H%M%S", &tm);
}

#define PAGE_R_OK       0
#define PAGE_R_READ    -1
#define PAGE_R_SINK    -2
#define PAGE_R_CANCEL  -3

static int emit(urf_ctx_t *c, const uint8_t *data, size_t len)
{
    return c->sink(c->sink_ctx, data, len) == 0 ? 0 : -1;
}

/* 打印一页：几何映射 + 逐行编码 + ESC(F 块输出 + IVEC 作业封装。
 * af 为 NULL 时按整页 contain 映射；af 为扫描遍得到的包围盒且占比落在
 * 「小页居中/偏置放置」区间时，自动裁掉外围白边并把内容按 1.2 倍放大
 * （不超过可打印区 96%），并在居中基础上向纸顶方向再上提 AUTOFIT_RAISE 行。 */
static int print_page(urf_ctx_t *c, bool eff_mono, const bbox_t *af)
{
    int fx0 = 0, fy0 = 0, fw = (int)c->srcW, fh = (int)c->srcH;
    bool autofit = false;
    int pw = 100, ph = 100;
    if (af && af->x1 >= af->x0 && af->y1 >= af->y0) {
        int bw = af->x1 - af->x0 + 1, bh = af->y1 - af->y0 + 1;
        pw = bw * 100 / (int)c->srcW;
        ph = bh * 100 / (int)c->srcH;
        if (pw >= AUTOFIT_MIN_W && pw <= AUTOFIT_MAX_W &&
            ph >= AUTOFIT_MIN_H && ph <= AUTOFIT_MAX_H) {
            fx0 = af->x0; fy0 = af->y0; fw = bw; fh = bh;
            autofit = true;
        }
    }
    int dw, dh, dx, dy;
    int scale_pct = 100;
    if (autofit) {
        int limW = PAGE_W * AUTOFIT_FILL / 100;
        int limH = CONTENT_H * AUTOFIT_FILL / 100;
        scale_pct = AUTOFIT_SCALE;
        int sw = limW * 100 / fw;               /* 宽度上限允许的百分比 */
        int sh = limH * 100 / fh;               /* 高度上限允许的百分比 */
        if (sw < scale_pct) scale_pct = sw;
        if (sh < scale_pct) scale_pct = sh;
        dw = (int)(((int64_t)fw * scale_pct + 50) / 100);
        dh = (int)(((int64_t)fh * scale_pct + 50) / 100);
        if (dw > limW) dw = limW;
        if (dh > limH) dh = limH;
    } else {
        int availW = PAGE_W, availH = CONTENT_H;
        uint64_t lhs = (uint64_t)availW * fh;
        uint64_t rhs = (uint64_t)availH * fw;
        if (lhs <= rhs) {
            dw = availW;
            dh = (int)(((uint64_t)fh * availW * 2 + fw) / (2 * fw));
        } else {
            dh = availH;
            dw = (int)(((uint64_t)fw * availH * 2 + fh) / (2 * fh));
        }
    }
    if (dw > PAGE_W) dw = PAGE_W;
    if (dh > CONTENT_H) dh = CONTENT_H;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    dx = (PAGE_W - dw) / 2;
    dy = (CONTENT_H - dh) / 2;
    if (autofit) {
        dy -= AUTOFIT_RAISE;
        if (dy < 0) dy = 0;
    }

    for (int x = 0; x < PAGE_W; x++) {
        if (x < dx || x >= dx + dw) {
            c->xmap[x] = 0xFFFF;
        } else {
            int sx = fx0 + (int)(((int64_t)(x - dx) * fw) / dw);
            if (sx > fx0 + fw - 1) sx = fx0 + fw - 1;
            if (sx >= (int)c->srcW) sx = (int)c->srcW - 1;
            c->xmap[x] = (uint16_t)sx;
        }
    }
    ESP_LOGI(TAG, "fit %ux%u%s -> %dx%d at (%d,%d), %s", (unsigned)c->srcW, (unsigned)c->srcH,
             autofit ? " (autofit)" : "", dw, dh, dx, dy, eff_mono ? "mono" : "color");
    if (autofit) {
        ESP_LOGI(TAG, "autofit: bbox x=%d..%d y=%d..%d = %dx%d (%d%%w %d%%h) -> %dx%d, scale %d%%, raise %d rows",
                 af->x0, af->x1, af->y0, af->y1, fw, fh, pw, ph, dw, dh, scale_pct, AUTOFIT_RAISE);
    }

    char ts[15];
    make_timestamp(ts);
    if (ivec_write_job_start(c->sink, c->sink_ctx, ts, "linux") != 0) return PAGE_R_SINK;
    if (eff_mono) {
        if (emit(c, BJR_PROLOGUE_MONO, sizeof(BJR_PROLOGUE_MONO)) != 0) return PAGE_R_SINK;
    } else {
        if (emit(c, BJR_PROLOGUE_COLOR, sizeof(BJR_PROLOGUE_COLOR)) != 0) return PAGE_R_SINK;
    }
    int nblank = (TOP_MARGIN / 8) * (eff_mono ? 1 : 4);
    for (int i = 0; i < nblank; i++) {
        if (emit(c, BLANK_BLOCK, sizeof(BLANK_BLOCK)) != 0) return PAGE_R_SINK;
    }

    c->cur_sy = -1;
    c->repeat_left = 0;
    bbox_reset(c);
    int rc = 0;

    if (eff_mono) {
        const uint8_t *group[8];
        for (int y = 0; y < CONTENT_H; y++) {
            if (c->bs.cancel && *c->bs.cancel) return PAGE_R_CANCEL;
            uint8_t *slot = NULL;
            if (y >= dy && y < dy + dh) {
                int sy = fy0 + (int)(((int64_t)(y - dy) * fh) / dh);
                if (sy > fy0 + fh - 1) sy = fy0 + fh - 1;
                if (sy >= (int)c->srcH) sy = (int)c->srcH - 1;
                if (fetch_row(c, sy) != 0) return c->bs.canceled ? PAGE_R_CANCEL : PAGE_R_READ;
                slot = c->pool + (size_t)rc * ROW_BYTES;
                encode_mono_row(c, y, c->linebuf, slot);
            }
            group[rc++] = slot;
            if (rc == 8) {
                int n = pack_block(c->blk, group, ROW_BYTES);
                if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
                rc = 0;
            }
        }
        if (rc) {
            while (rc < 8) group[rc++] = NULL;
            int n = pack_block(c->blk, group, ROW_BYTES);
            if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
        }
    } else {
        const uint8_t *gC[8], *gM[8], *gY[8], *gK[8];
        uint8_t *pc = c->pool;
        uint8_t *pm = pc + 8 * PLANE_C_BYTES;
        uint8_t *py = pm + 8 * PLANE_M_BYTES;
        uint8_t *pk = py + 8 * PLANE_Y_BYTES;
        for (int y = 0; y < CONTENT_H; y++) {
            if (c->bs.cancel && *c->bs.cancel) return PAGE_R_CANCEL;
            if (y >= dy && y < dy + dh) {
                int sy = fy0 + (int)(((int64_t)(y - dy) * fh) / dh);
                if (sy > fy0 + fh - 1) sy = fy0 + fh - 1;
                if (sy >= (int)c->srcH) sy = (int)c->srcH - 1;
                if (fetch_row(c, sy) != 0) return c->bs.canceled ? PAGE_R_CANCEL : PAGE_R_READ;
                uint8_t *rc_ = pc + (size_t)rc * PLANE_C_BYTES;
                uint8_t *rm  = pm + (size_t)rc * PLANE_M_BYTES;
                uint8_t *ry  = py + (size_t)rc * PLANE_Y_BYTES;
                uint8_t *rk  = pk + (size_t)rc * PLANE_K_BYTES;
                encode_color_row(c, y, c->linebuf, rc_, rm, ry, rk);
                gC[rc] = rc_; gM[rc] = rm; gY[rc] = ry; gK[rc] = rk;
            } else {
                gC[rc] = gM[rc] = gY[rc] = gK[rc] = NULL;
            }
            rc++;
            if (rc == 8) {
                int n;
                n = pack_block(c->blk, gC, PLANE_C_BYTES);
                if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
                n = pack_block(c->blk, gM, PLANE_M_BYTES);
                if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
                n = pack_block(c->blk, gY, PLANE_Y_BYTES);
                if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
                n = pack_block(c->blk, gK, PLANE_K_BYTES);
                if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
                rc = 0;
            }
        }
        if (rc) {
            while (rc < 8) { gC[rc] = gM[rc] = gY[rc] = gK[rc] = NULL; rc++; }
            int n;
            n = pack_block(c->blk, gC, PLANE_C_BYTES);
            if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
            n = pack_block(c->blk, gM, PLANE_M_BYTES);
            if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
            n = pack_block(c->blk, gY, PLANE_Y_BYTES);
            if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
            n = pack_block(c->blk, gK, PLANE_K_BYTES);
            if (n < 0 || emit(c, c->blk, (size_t)n) != 0) return PAGE_R_SINK;
        }
    }

    /* 把本页剩余的 URF 行数据读完（RLE 必须顺序解码才能找到下一字节） */
    if (fetch_row(c, (int)c->srcH - 1) != 0) return c->bs.canceled ? PAGE_R_CANCEL : PAGE_R_READ;

    if (emit(c, BJR_EPILOGUE, sizeof(BJR_EPILOGUE)) != 0) return PAGE_R_SINK;
    if (ivec_write_job_end(c->sink, c->sink_ctx) != 0) return PAGE_R_SINK;
    return PAGE_R_OK;
}

/* ---------------- 两种输入源：内存回放 / 前缀+HTTP 流 ---------------- */
typedef struct {
    const uint8_t *buf;
    size_t len, pos;
} mem_rd_t;

static int mem_rd(void *ctx, uint8_t *out, size_t cap)
{
    mem_rd_t *m = (mem_rd_t *)ctx;
    if (m->pos >= m->len) return 0;
    size_t n = m->len - m->pos;
    if (n > cap) n = cap;
    memcpy(out, m->buf + m->pos, n);
    m->pos += n;
    return (int)n;
}

typedef struct {
    const uint8_t *pre;
    size_t pre_len, pre_pos;
    urf_read_fn rd;
    void *rdctx;
} pref_rd_t;

static int pref_rd(void *ctx, uint8_t *out, size_t cap)
{
    pref_rd_t *p = (pref_rd_t *)ctx;
    if (p->pre_pos < p->pre_len) {
        size_t n = p->pre_len - p->pre_pos;
        if (n > cap) n = cap;
        memcpy(out, p->pre + p->pre_pos, n);
        p->pre_pos += n;
        return (int)n;
    }
    return p->rd(p->rdctx, out, cap);
}

static void log_bbox(urf_ctx_t *c)
{
    if (c->bb_x1 >= 0 && c->bb_y1 >= 0) {
        int bw = c->bb_x1 - c->bb_x0 + 1, bh = c->bb_y1 - c->bb_y0 + 1;
        int W = (int)c->srcW, H = (int)c->srcH;
        ESP_LOGI(TAG, "content bbox x=%d..%d (%d%%w) y=%d..%d (%d%%h), margins L%d%% R%d%% T%d%% B%d%%",
                 c->bb_x0, c->bb_x1, (int)((int64_t)bw * 100 / W),
                 c->bb_y0, c->bb_y1, (int)((int64_t)bh * 100 / H),
                 (int)((int64_t)c->bb_x0 * 100 / W), (int)((int64_t)(W - 1 - c->bb_x1) * 100 / W),
                 (int)((int64_t)c->bb_y0 * 100 / H), (int)((int64_t)(H - 1 - c->bb_y1) * 100 / H));
    } else {
        ESP_LOGI(TAG, "content bbox: (blank page)");
    }
}

/* 解析 URF 文件头与各页页头。
 * scan_only：只解码全部行求内容包围盒（不向 USB 输出），把每页 bbox 写入 bbs[]；
 * 否则打印输出，af 取 bbs[pi]（NULL 则整页映射）。bbs==NULL 表示流式单遍打印。 */
static urf_result_t run_doc(urf_ctx_t *c, bool force_mono, bool scan_only, bbox_t *bbs, int maxbb)
{
    uint8_t fh[12];
    int r = bs_read(&c->bs, fh, sizeof(fh));
    if (r != 0) return c->bs.canceled ? URF_ERR_CANCELED : URF_ERR_NOT_URF;
    if (memcmp(fh, "UNIRAST", 7) != 0) {
        ESP_LOGW(TAG, "not URF, magic=%02x %02x %02x %02x %02x %02x %02x",
                 fh[0], fh[1], fh[2], fh[3], fh[4], fh[5], fh[6]);
        return URF_ERR_NOT_URF;
    }
    uint32_t pages = be32(fh + 8);
    bool until_eof = (pages == 0xFFFFFFFFu);
    if (pages == 0) pages = 1;
    bool log_hdr = !scan_only;
    if (log_hdr)
        ESP_LOGI(TAG, "URF stream pages=%u%s mono_mode=%d", (unsigned)pages,
                 until_eof ? "(until EOF)" : "", force_mono ? 1 : 0);

    for (uint32_t pi = 0; until_eof || pi < pages; pi++) {
        uint8_t ph[32];
        int pr = bs_read(&c->bs, ph, sizeof(ph));
        if (pr == 1) {
            if (pi > 0) return URF_OK;
            return URF_ERR_NOT_URF;
        }
        if (pr != 0) return c->bs.canceled ? URF_ERR_CANCELED : URF_ERR_IO;
        int bpp = ph[0];
        uint32_t w = be32(ph + 12), h = be32(ph + 16), dpi = be32(ph + 20);
        if ((bpp != 8 && bpp != 24) || w < 16 || w > MAX_SRC_W || h < 1 || h > MAX_SRC_H) {
            ESP_LOGW(TAG, "unsupported page header: bpp=%d %ux%u dpi=%u", bpp, (unsigned)w,
                     (unsigned)h, (unsigned)dpi);
            return URF_ERR_NOT_URF;
        }
        c->bpp = bpp;
        c->px_bytes = bpp / 8;
        c->srcW = w;
        c->srcH = h;
        bool eff_mono = force_mono || (bpp == 8);

        if (scan_only) {
            c->track = true;
            c->cur_sy = -1;
            c->repeat_left = 0;
            bbox_reset(c);
            int64_t t0 = esp_timer_get_time() / 1000;
            if (fetch_row(c, (int)h - 1) != 0)
                return c->bs.canceled ? URF_ERR_CANCELED : URF_ERR_IO;
            if (bbs && (int)pi < maxbb) {
                bbs[pi].x0 = c->bb_x0;
                bbs[pi].x1 = c->bb_x1;
                bbs[pi].y0 = c->bb_y0;
                bbs[pi].y1 = c->bb_y1;
            }
            ESP_LOGI(TAG, "scan page %u: %ux%u bpp=%d in %lld ms", (unsigned)(pi + 1),
                     (unsigned)w, (unsigned)h, bpp,
                     (long long)(esp_timer_get_time() / 1000 - t0));
            log_bbox(c);
            continue;
        }

        const bbox_t *af = NULL;
        if (bbs && (int)pi < maxbb && bbs[pi].x1 >= bbs[pi].x0 && bbs[pi].y1 >= bbs[pi].y0)
            af = &bbs[pi];
        c->track = (bbs == NULL);      /* 缓冲两遍模式：扫描遍已求过 bbox，输出遍不再扫 */
        ESP_LOGI(TAG, "page %u: %ux%u bpp=%d colorspace=%u dpi=%u -> %s", (unsigned)(pi + 1),
                 (unsigned)w, (unsigned)h, bpp, ph[1], (unsigned)dpi, eff_mono ? "mono" : "color");
        int64_t t0 = esp_timer_get_time() / 1000;
        int rr = print_page(c, eff_mono, af);
        if (rr == PAGE_R_CANCEL) return URF_ERR_CANCELED;
        if (rr == PAGE_R_SINK)   return URF_ERR_USB;
        if (rr != PAGE_R_OK)     return URF_ERR_IO;
        if (c->track) log_bbox(c);
        ESP_LOGI(TAG, "page %u done in %lld ms", (unsigned)(pi + 1),
                 (long long)(esp_timer_get_time() / 1000 - t0));
    }
    return URF_OK;
}

urf_result_t urf_print_stream(urf_read_fn rd, void *ctx, ivec_sink_t sink, void *sink_ctx,
                              bool force_mono, volatile bool *cancel)
{
    init_tables();
    urf_result_t res = URF_ERR_IO;
    uint8_t *spool = NULL;
    urf_ctx_t *c = ps_alloc(sizeof(*c));
    if (!c) return URF_ERR_NOMEM;
    memset(c, 0, sizeof(*c));
    c->linebuf = ps_alloc(LINE_CAP);
    c->xmap = ps_alloc(PAGE_W * sizeof(uint16_t));
    c->pool = ps_alloc(POOL_BYTES);
    c->blk = ps_alloc(BLK_CAP);
    if (!c->linebuf || !c->xmap || !c->pool || !c->blk) {
        res = URF_ERR_NOMEM;
        goto done;
    }
    c->bs.cancel = cancel;
    c->sink = sink;
    c->sink_ctx = sink_ctx;
    c->track = true;

    /* 先尝试把整份文档读入 PSRAM：能完整缓冲才能做两遍（先测内容包围盒、再打印），
     * 从而实现「小页内容自动裁白边放大铺满」；超过上限则保持原来的流式整页映射。 */
    spool = ps_alloc(URF_SPOOL_CAP);
    size_t slen = 0;
    bool spool_eof = false;
    if (spool) {
        while (slen < URF_SPOOL_CAP) {
            if (cancel && *cancel) { res = URF_ERR_CANCELED; goto done; }
            size_t want = URF_SPOOL_CAP - slen;
            if (want > 8192) want = 8192;
            int n = rd(ctx, spool + slen, want);
            if (n < 0) { res = URF_ERR_IO; goto done; }
            if (n == 0) { spool_eof = true; break; }
            slen += (size_t)n;
        }
    }

    if (spool && spool_eof) {
        ESP_LOGI(TAG, "document buffered: %u bytes (PSRAM free %u), auto-fit enabled",
                 (unsigned)slen, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        mem_rd_t m = { spool, slen, 0 };
        c->bs.rd = mem_rd;
        c->bs.rdctx = &m;
        c->bs.pos = c->bs.len = 0;
        c->bs.eof = false;
        c->bs.canceled = false;

        bbox_t bbs[URF_MAX_PAGES];
        for (int i = 0; i < URF_MAX_PAGES; i++) {
            bbs[i].x0 = 0; bbs[i].x1 = -1; bbs[i].y0 = 0; bbs[i].y1 = -1;
        }
        res = run_doc(c, force_mono, true, bbs, URF_MAX_PAGES);
        if (res == URF_OK) {
            m.pos = 0;
            c->bs.pos = c->bs.len = 0;
            c->bs.eof = false;
            c->bs.canceled = false;
            res = run_doc(c, force_mono, false, bbs, URF_MAX_PAGES);
        }
        goto done;
    }

    if (spool && slen > 0) {
        ESP_LOGW(TAG, "document exceeds %u bytes (read %u), streaming without auto-fit",
                 (unsigned)URF_SPOOL_CAP, (unsigned)slen);
        pref_rd_t pr = { spool, slen, 0, rd, ctx };
        c->bs.rd = pref_rd;
        c->bs.rdctx = &pr;
    } else {
        if (!spool) ESP_LOGW(TAG, "PSRAM spool unavailable, streaming without auto-fit");
        c->bs.rd = rd;
        c->bs.rdctx = ctx;
    }
    c->bs.pos = c->bs.len = 0;
    c->bs.eof = false;
    c->bs.canceled = false;
    res = run_doc(c, force_mono, false, NULL, 0);

done:
    if (spool) free(spool);
    if (c) {
        if (c->linebuf) free(c->linebuf);
        if (c->xmap) free(c->xmap);
        if (c->pool) free(c->pool);
        if (c->blk) free(c->blk);
        free(c);
    }
    return res;
}

const char *urf_result_str(urf_result_t r)
{
    switch (r) {
    case URF_OK: return "ok";
    case URF_ERR_NOT_URF: return "not-urf-or-unsupported";
    case URF_ERR_IO: return "read-error";
    case URF_ERR_USB: return "usb-write-error";
    case URF_ERR_CANCELED: return "canceled";
    case URF_ERR_NOMEM: return "no-memory";
    default: return "unknown";
    }
}
