/* SPDX-License-Identifier: MIT */
#pragma once
#include "esp_err.h"
/* IPP/1.1 服务：只接受 document-format = application/octet-stream（BJRaster3 BJR520 流），
 * 其余格式明确拒绝而不是虚报能力。 */
esp_err_t ipp_server_start(void);
