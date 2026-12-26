# v6.0 — Canon G2810 × ESP32-S3 无线打印桥（首个公开版）

> Tag：`v6.0`　｜　仓库：<https://github.com/NidayeXNI/g2810-esp32s3-airprint>

一块 **ESP32-S3-WROOM-1-N16R8** 接上普通 USB 打印机 **Canon PIXMA G2810**，把它变成可信家庭局域网里的无线打印机：iPhone / iPad / Mac 走 AirPrint 系统直打；任意手机 / 电脑浏览器打开 `/console` 即可打印图片、PDF、TXT；Windows 电脑附带本地转换桥，Word / Excel / PPT 一键转 PDF 后打印。

![A4 打印效果示意](https://raw.githubusercontent.com/NidayeXNI/g2810-esp32s3-airprint/main/docs/images/print-preview.png)

## 主要特性

- **AirPrint（iPhone / iPad / Mac 系统打印）**：mDNS 广播 `_ipp._tcp`，6631 端口 IPP + `image/urf` 流式解码；支持彩色 / 黑白、A4、多页；自动裁白边并放大（1.2 倍，上限 96%）。
- **内嵌网页控制台 `/console`**：单文件离线页面内嵌于固件，手机 / 电脑浏览器打开即用；PDF 由 pdf.js 渲染，支持图片、PDF、TXT、多文件、页码选择（`2`、`1,3-5`）、彩色 / 黑白、清冷 / 标准 / 偏暖风格。
- **v6 版式算法**：墨迹按整张 A4 居中并限制在可打印区（纸顶 29.6–289.0 mm）；「完整打印」自动去白边放大居中；「铺满 A4」对文档若每边会裁超过 3.5% 墨迹自动退为“刚好铺满、不裁内容”，图片保持整页裁边铺满；支持横向（旋转 90° 印在纵向 A4 上，出纸后转纸阅读）。
- **彩色明亮化 v5**：gamma 1.16 + 黑色墨水占比 70%（减少黑墨添加），彩色打印更亮更通透。
- **Windows Office 转换桥**：`127.0.0.1:18765` 本地 HTTP 服务（零第三方 Python 依赖），Word / Excel / PPT 经 COM 导出 PDF 后自动加入控制台列表；Excel 强制 A4 + 1 页宽 + 窄边距（MS Excel 优先，WPS 兜底）；PowerShell 脚本开机自启。
- **首次配网**：开放热点 `G2810-Print-Setup`（`192.168.4.1`）网页配网，凭据存 NVS；之后自动连路由器。
- **固件栈**：ESP-IDF v5.4.0；USB Host Printer Class（`04A9:183A`，EP_OUT `0x01` / EP_IN `0x82`）；Canon IVEC V1 会话 + BJRaster3（BJR520）600 dpi 光栅；8 MB Octal PSRAM。

## 已验证平台（真机）

| 平台 | 使用方式 | 状态 |
|---|---|---|
| iPhone / iPad / Mac | 系统打印菜单（AirPrint） | ✅ 已验证 |
| Windows 10/11 + Office / WPS | 浏览器控制台 + 本地转换桥（Word / Excel / PPT） | ✅ 已验证 |
| Android 手机 | Chrome 打开 `/console` →「PDF / 图片打印」选图直打（安卓系统打印菜单只认 PDF/PWG-Raster/PCLm，不兼容 AirPrint URF，不会出现 G2810） | ✅ 已验证 |

## 发布附件（可上传到本 Release）

| 附件（来自仓库 `prebuilt/`） | 大小 | SHA-256 | 说明 |
|---|---|---:|---|---|
| `g2810_ipprint_bridge.bin` | 2,454,256 B | `8a3deecd3a16a8d218b6b5b27b7c1dcbf9fa42aece7df7a55eee74829b7d081d` | 固件 app，烧录到 `0x10000` |
| `console.html` | 1,461,317 B | `51ad014816e6e3856658ce878b27458aaf07176c80fe206919f33487aceedae7` | 单文件离线控制台，浏览器直接打开也可用 |
| `boot/bootloader.bin` | 21,008 B | `c9452c81d3d7ba849c1ed3e3ba24771696703a713dcfd2f2b2bcf030c701875d` | 首次烧录：`0x0` |
| `boot/partition-table.bin` | 3,072 B | `2d1f7073f9577b7db5cb62fadd3d2ff908867c2e8c7bbea0c8d72c92b0174aa4` | 首次烧录：`0x8000` |
| `boot/ota_data_initial.bin` | 8,192 B | `7d2c7ac4888bfd75cd5f56e8d61f69595121183afc81556c876732fd3782c62f` | 首次烧录：`0xf10000` |

校验：`prebuilt/SHA256SUMS.txt`。

## 快速开始

**1. 烧录预编译固件**（16 MB Flash，示例端口 `COM12`）

```bash
pip install esptool
esptool.py --chip esp32s3 -p COM12 -b 460800 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0      prebuilt/boot/bootloader.bin \
  0x8000   prebuilt/boot/partition-table.bin \
  0xf10000 prebuilt/boot/ota_data_initial.bin \
  0x10000  prebuilt/g2810_ipprint_bridge.bin
```

**2. 接线要点**：G2810 的 USB-B 接到 ESP32-S3 开发板的 **USB Host / OTG 口**（GPIO19=D−、GPIO20=D+）；部分开发板背面有 `IN-OUT` / `USB-OTG` 焊盘（J4），**必须短接**，否则 OTG 口不供电、打印机枚举失败。ESP32-S3 仅支持 2.4 GHz Wi-Fi。

**3. 配网**：连接热点 `G2810-Print-Setup` → 打开 `http://192.168.4.1` → 选择家里 2.4 GHz Wi-Fi 并保存。串口日志会打印 `STA got ip: 192.168.x.x`。

**4. 使用**：

- iPhone / iPad / Mac：系统「打印」列表出现 `Canon G2810`；
- 任意浏览器：打开 `http://<设备IP>/console`，选图片 / PDF，设置色彩、方向、缩放后「开始打印」；
- Windows Office：进入 `bridge/` 双击 `安装转换桥自启.bat`，再在控制台点「WORD / EXCEL / PPT 转换并打印」。

推荐参数：**Excel** 宽表用「横向」+「完整打印」；**PPT** 用「横向」+「完整打印」；**Word** 用「纵向」+「完整打印」；**图片 / PDF** 按需选「铺满 A4」或「完整打印」。

## 已知限制

- 仅在 **Canon G2810** 上完成完整标定（BJRaster3 几何、色彩、AirPrint）；G2010 / G2811 等同系列机型理论上接近但**未验证**。
- **无鉴权、无 TLS**：仅限可信家庭局域网使用，请勿端口映射到公网。
- **不做外网远程打印**：不提供公网转发 / 云中继 / 异地组网方案。
- 安卓系统打印菜单不兼容 URF，请用浏览器控制台；AirPrint 份数固定 1、单面。
- `convert.ps1` 修改后必须保存为 **UTF-8 with BOM + CRLF**（Windows PowerShell 5.1 否则按 GBK 解析报错）。

## 文档

- 仓库 [`README.md`](https://github.com/NidayeXNI/g2810-esp32s3-airprint/blob/main/README.md)：功能、接线、烧录、配网、转换桥、推荐参数
- 仓库 [`docs/DESIGN.md`](https://github.com/NidayeXNI/g2810-esp32s3-airprint/blob/main/docs/DESIGN.md)：协议逆向、BJRaster3 格式、标定数据与全部踩坑记录

## 许可与致谢

- 本项目代码采用 **MIT License**；`console/pdf.min.js`、`pdf.worker.min.js` 为 Mozilla pdf.js（Apache-2.0）；基于 ESP-IDF v5.4.0（Apache-2.0）。
- 协议逆向参考了开源社区的工作：`foozio/canon-g2010-macos`、`Vim-01/pixma-g2010-rs`、`noble6/canon-universal-driver`、Gimp-print 邮件列表等，感谢这些前人的记录。
- 与 Canon 公司无任何关联；未使用或分发任何 Canon 官方固件 / 驱动文件。
