/* SPDX-License-Identifier: MIT */
#include "bjr520.h"
#include <string.h>

/* BJR520 约定的 600x600 dpi ESC ( d 参数（大端 u16） */
static const uint8_t DPI_600[] = { 0x1B, '(', 'd', 0x04, 0x00, 0x02, 0x58, 0x02, 0x58 };

esp_err_t bjr520_inspect(const uint8_t *data, size_t len, bjr520_info_t *out)
{
    if (!data || !out || len < 16) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->bytes_checked = (uint32_t)len;

    /* ESC [ K 进入 BJRaster3 命令模式 */
    if (len >= 7 && data[0] == 0x1B && data[1] == '[' && data[2] == 'K') {
        out->has_enter_mode = true;
    }

    size_t limit = len < 4096 ? len : 4096;   /* 头部检查前 4 KB 即可覆盖 prologue 与首批 ESC(F */
    for (size_t i = 0; i + 2 < limit; i++) {
        if (data[i] == 0x1B && data[i + 1] == '(') {
            if (data[i + 2] == 'F') out->esc_f_blocks++;
            if (i + sizeof(DPI_600) <= limit && memcmp(data + i, DPI_600, sizeof(DPI_600)) == 0) {
                out->has_600dpi = true;
            }
        } else if (data[i] == 0x0C) {
            out->has_form_feed = true;
        }
    }
    return ESP_OK;
}
