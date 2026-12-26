# Canon G2810 + ESP32-S3 无线打印方案（BJRaster3 / BJR520）

> 本文是开发过程的设计与实测记录整理；文中「编号 x」为开发期间测试样张编号。仓库入口与使用说明见根目录 [README](../README.md)。

> 本方案已按用户实际打印机 **Canon PIXMA G2810（G2010 系列，USB `04A9:183A`）** 全量重写。
> 原 G2030 方案仅作历史参考，不再适用于本机。

## 一、结论与型号更正的关键影响

型号更正**不是改名**，两台打印机的 USB 打印引擎不同，页数据格式必须重写：

| 项目 | 原方案 G2030 | 现方案 G2810（G2010 系列） |
|---|---|---|
| USB VID:PID | — | `04A9:183A` |
| IEEE-1284 CID | `CA_IVEC1TYPE4_IJP` | **`CA_BJR520_IJP`** |
| IEEE-1284 CMD | IVEC | `BJRaster3,IVEC` |
| 页数据 | PWG Raster (`RaS2`) + 8bit sRGB + 修正 PackBits | **BJRaster3 (`BJR520`)** + CMYK 位平面 + `ESC ( F` 8 行块 + PackBits |
| IVEC 会话 | IVEC V2 `SendData` | **IVEC V1：`ModeShift(ijmode=1)` 后直接发裸 BJRaster3，无 `SendData` XML 包装** |
| 位平面结构 | 3 通道 8bit/通道 | **K 1bpp / C 2bpp / M 2bpp / Y 1bpp，共 3600 B/行** |
| 分辨率 / A4 可打印区 | 600dpi / 4800×6826 | 600dpi / 4800×6826（相同） |

依据：
- `foozio/canon-g2010-macos` 对 G2010 的 IEEE-1284 实测与逆向笔记（`CMD:BJRaster3,IVEC; CID:CA_BJR520_IJP`）；
- `Vim-01/pixma-g2010-rs` 的 G2010 硬件验证矩阵与 BJR520 编码实现；
- Gimp-print 邮件列表对 Canon `ESC ( F` / `ESC ( t` / `ESC ( L` 的抓包说明；
- `noble6/canon-universal-driver` 的 IVEC XML 字节布局（其 164 个逐字节验证机型中不含 G2010）。

## 二、端到端链路

```
手机离线 APP（生成 BJRaster3）
  │ IPP/1.1 Print-Job，document-format=application/octet-stream
  ▼
ESP32-S3-WROOM-1-N16R8（SoftAP 配网 + IPP :631 + mDNS + IVEC V1 会话 + 裸 BJRaster3 流式转发）
  │ USB Host Printer Class 0x07 bulk OUT（GPIO19=D- / GPIO20=D+）
  ▼
Canon G2810（USB 直连，自带电源）
```

**系统发现说明**：mDNS 同时广播 `application/octet-stream`（旧 631 控制端用）与 `image/urf`（AirPrint，6631），**iPhone / iPad / Mac 已在系统「打印」菜单直接发现并出纸**（见第十节）；Windows 系统级驱动发现仍不会自动识别，电脑端可走控制端页面或其 Office 转换桥，Windows 打印到 G2810 亦可指向旧 631 端口（BJRaster3）。

## 三、硬件接线与红线核对

| 项目 | 配置 | 说明 |
|---|---|---|
| 主控 | ESP32-S3-WROOM-1-N16R8 | 16 MB Quad Flash / 8 MB Octal PSRAM，CPU 240 MHz |
| USB OTG | GPIO19 (D−) / GPIO20 (D+) | 接 G2810 的 USB-B 口，作为 USB Host |
| 串口日志 | GPIO43 (TX0) / GPIO44 (RX0) | CH340C USB-UART，烧录与调试用 COM12 |
| RGB 灯 | GPIO48 | 板载 |
| 供电 | 5V-IN / 3.3V | **G2810 自带电源，不需要 ESP32 给打印机供电**；VBUS 仅作主机在线信号 |
| IN-OUT 焊盘（J4） | **已短接（必做）** | 板上 D1 单向供电，右侧 COM 口 5V 不反送 OTG VBUS；短接背面 `IN-OUT`/`USB-OTG` 旁 J4 后 G2810 才枚举成功 |
| 禁用 GPIO | 26~32（Flash）、33~37（PSRAM）、0/3/45/46（strapping）、39~42（JTAG） | 严禁复用 |

G2810 必须接开发板**左侧原生 OTG 口**；右侧 USB 口是 CH340 串口，仅供供电与烧录。

## 四、BJRaster3 (BJR520) 数据格式

单页独立作业，结构如下：

1. **Prologue**（`bjr520Prologue()`）
   - `ESC [ K 02 00 00 0F`：进入 BJRaster3 模式
   - `ESC ( b 01 00 01`：启用 PackBits
   - `ESC ( q 01 00 01`：页 ID
   - `ESC ( d 04 00 02 58 02 58`：600×600 dpi
   - `ESC ( t 18 00` + 24 字节位深表：`80 80 01 01 00 02 | 02 00 03 | 02 00 03 | 01 00 02 | 00×9`
   - `ESC ( c 03 00 [30|31] 00 02`：彩色 / 单色
   - `ESC ( p 2E 00` + 46 字节 A4 几何：`ph_60=682, pw_60=480, dpi=600, left=83, top=75, printable=4800×6826, phys=4961×7016`
   - `ESC ( P 09 00 00 03 ... FF`：A4 纸张代码 0x03
   - `ESC ( l 03 00 34 00 00`：后部纸盒
   - `ESC ( v 01 00 00`、`ESC ( I 01 00 01`（多扫描行块）、`ESC ( J 01 00 08`（8 行/块）
   - `ESC ( L`：彩色 `CMYK`，单色 `K`
2. **每 8 行一个 `ESC ( F` 块**（共 `ceil(6826/8)=854` 块）
   - 每行 3600 B：K 600 B（1bpp）+ C 1200 B（2bpp）+ M 1200 B（2bpp）+ Y 600 B（1bpp），MSB first
   - RGB → CMYK 用 4×4 Bayer 有序抖动，GCR 黑色由 PGBK 承担
   - 每行 PackBits 压缩（`0x00..0x7F` literal，`0x81..0xFF` repeat），尾随 `0x80` 行结束标记；全白行仅发 `0x80`
3. **Epilogue**：`0x0C`（换页）+ `ESC ( b 01 00 00` + `ESC @`

固件按 Canon 官方 MP Drivers v1.04 真实抓包（`（本地测试脚本）`）发送 IVEC V1 会话：`4B 00 PowerOn(device,ModeA)` → `5B 00 StartJob(bidi=0,host_environment=windows)` → `GetCapability(device/print)` → `GetStatus(device)` → `SetJobConfiguration(datetime)` → `VendorCmd(ModeShift, ijmode=1)` → **裸 BJRaster3** → `EndJob`。仅做轻量校验（`bjr520.c`），页数据以 4 KB 分片流式转发，不整页缓存。

## 五、交付文件

| 路径 | 说明 |
|---|---|
| `console/` | 离线 PWA：`index.html`、离线 `pdf.min.js`/`pdf.worker.min.js`、`manifest.json`、`sw.js` |
| `firmware/main/` | 完整固件源码（`app_main.c`、`usb_printer.c`、`ivec.c`、`bjr520.c`、`ipp_server.c`、`prov_portal.c`、`mdns_adv.c`） |
| `prebuilt/g2810_ipprint_bridge.bin` | 可烧录 app 镜像 |
| `firmware/` | 纯英文路径编译工程（避免中文路径链接失败） |
| `（本地测试脚本）` | 24 项 BJR520 数据格式自检脚本 |

AP 名称 `G2810-Print-Setup`（`192.168.4.1`），mDNS `g2810print.local`，NVS 命名空间 `g2810wifi`。

## 六、使用与真机验证

1. 手机连家里路由器 `家里的 Wi-Fi`（与 ESP32 同网段，页面已移除配网热点模块）。
2. 打开 `G2810手机打印控制端_单文件版.html`（设备地址默认 `192.168.x.x`），点「测试连接」确认设备在线、USB 就绪。
3. 导入图片 / PDF / 文档，选色彩与排版后打印；WORD / EXCEL / PPT 在电脑上双击「启动Office转换桥.bat」后可直接点对应按钮一键转换并打印，手机端仍先在 WPS 里「输出为 PDF」。
4. **真机打印验证**需将 G2810 的 USB 线从电脑拔下，改接 ESP32-S3 **左侧 OTG 口**，再打印一张纯黑白文字或图片。

### 真机验证参数（2026-12-24）

| 项目 | 实测值 |
|---|---|
| USB 枚举 | 短接 J4 后 `VID=0x04a9 PID=0x183a / printer ready` |
| SoftAP | `G2810-Print-Setup`，`192.168.4.1`（配网用；APSTA 同信道下热点数据不通，日常走局域网 IP） |
| STA / IPP | 路由器 `家里的 Wi-Fi`，`192.168.x.x:631`，`ipp://g2810print.local:631/ipp/print` |
| 黄金样本 | `（本地测试脚本）`（8582 B 真实驱动 BJR520 流） |
| 串口日志 | `BJR520 enter=1 600dpi=1 ff=1 escF=5 bytes=8582` → `job done, bjraster3=8582 bytes`，IPP 200 |
| **出纸结果** | **成功出纸，正确打印 `HELLO G2810 CAPTURE TEST 1234567890`** |

日常使用：手机连同一路由器 `家里的 Wi-Fi`，打开 `G2810手机打印控制端_单文件版.html`（默认 `192.168.x.x`），导入图片 / PDF / TXT 直接打印。

### 排障速查

| 现象 | 处理 |
|---|---|
| USB 未枚举 | 检查左侧 OTG 口与 J4 短接（`IN-OUT`/`USB-OTG` 旁尖对尖铜三角） |
| 配网页 431 | 保持 `CONFIG_HTTPD_MAX_REQ_HDR_LEN=2048` |
| 保存 Wi-Fi 报 `bad json` | 保持 `httpd_req_get_hdr_value_str()+strtoul()` 解析 Content-Length |
| `Failed to fetch` | 确认默认地址指向局域网 IP 且 `send_ipp_response()` 无重复 CORS 头 |
| 发送成功但不出纸 | 核对 `ivec.c` 必须是 V1 `ModeShift` 后裸 BJRaster3，**不要**加 IVEC V2 `SendData` XML |

## 七、已验证项

- ESP-IDF v5.4 编译通过，`g2810_ipprint_bridge.bin` 962,320 B（SHA-256 `5f5ab40ded30eabcb4c446ddebabf491a8cf6d8d83c311e1a2d1e90274d2538a`），烧录与启动日志干净（无 panic / WDT / httpd 端口冲突）。
- **真机端到端链路已打通**：手机端 IPP → ESP32-S3 → USB Host → Canon G2810，真实抓包 BJR520 黄金样本成功出纸并正确还原文本。
- **单色 BJR520 编码经 8 带标定页真机验证通过**：`（本地测试脚本） mono` 的带 1–8 全部完整、黑白正确、首尾黑线到位。标定得到三条硬约束：
  1. **位平面极性**：`0 = 喷墨，1 = 不喷墨`，`ESC ( F` 行结束标记 `0x80` 表示全 0x00（全黑）行；`rgbRowToBjr` 需在墨量累加后整体按位取反（白行全 `0xFF`、黑行 K 全 `0x00`）；
  2. **Prologue 几何参数不可改**：`ESC ( p` 的 `top=70`（索引 93，1/60 in × 600 dpi = 700 px）及纸张尺寸是强校验参数，改 `0` 或 `7` 均导致打印机直接忽略作业；
  3. **数据行数 `DATA_H = 6128`（766×8 行）**：因打印机固定从第 700 行开始喷墨，发 6826 行会把末尾约 700 行推出 A4；缩到 6128 行后 `700 + 6128 = 6828` 正好落在纸底，整页完整。
- `verify_bjr520.mjs` 24 项检查全部通过（含新极性：白行全 `0xFF`、黑行 K 全 `0x00`、红行 M/Y 有墨 C 无墨）。

## 八、彩色模式定稿（2026-12-25 真机标定通过）

通过 Edge 打印 `（本地测试脚本）` 到 `Canon G2810 Capture` 文件端口，取得官方彩色驱动流 `（本地测试脚本）`（1,029,322 B），并参照已在 G2010 真机验证的开源实现 `Vim-01/pixma-g2010-rs`（`crates/pixma-protocol/src/bjraster3.rs`、`crates/pixma-raster/src/pipeline.rs`）确定彩色规则。期间还发现并修复了 M 品红墨路断供（喷嘴检查页整列空白，清洗后恢复）。

彩色与单色的核心差异：

| 项 | 单色（ESC(c 0x31 / ESC(L K)） | 彩色（ESC(c 0x30 / ESC(L CMYK)） |
|---|---|---|
| Prologue | 官方单色 204 B（含 `ESC(e 00 4d)`） | 官方彩色前 191 B（到 `ESC(J 08`）+ `ESC(L CMYK)`，共 200 B；`ESC(C` 为 `0x00`，去掉 `ESC(e 00 4d)` |
| 数据组织 | 单行 3600 B = K(600)+C(1200)+M(1200)+Y(600) | **每 8 行分 4 个 `ESC(F` 块**：C(1200 B/行) → M(1200 B/行) → Y(600 B/行) → K(600 B/行) |
| 位平面极性 | `0 = 喷墨、1 = 不喷墨`（取反） | `0 = 不喷墨、值越大墨量越大`（不取反，全 0 行只发 `0x80`） |
| C/M 位深 | — | 2bpp、3 级，合法值仅 **0/1/2**（写 3 会导致整平面被忽略） |
| Y/K 位深 | — | 1bpp、0/1 |

**页面留白**：`ESC(p top=70` 为强校验不可改；顶部额外补 `TOP_MARGIN = 240` 行（≈1 cm，30 个 8 行块）全白，实际内容 `CONTENT_H = 5888` 行，总行数仍为 6128，既下移约 1 cm 又不裁底。

**真机结果**：8 带彩色标定页带 1–8 几何全对，带 7 八色块从左到右为 青 / 品红 / 黄 / 黑 / 红 / 绿 / 蓝 / 白，首尾黑线到位。手机端两个 HTML 已同步这套彩色编码，并保留黑白为默认选项。

## 九、控制端优化（2026-12-25）

### 彩色风格调节
`rgbRowToPlanar` 增加 `COLOR_STYLES`（清冷 / 标准 / 偏暖），黑白 `rgbRowToBjr` 不动。清冷档 `{cGain:1.06, mGain:0.97, yGain:0.90, yThr:0.56}`：纯黄 Y 覆盖率 100%→81.3%、纯红 Y 100%→81.3%、暖肤色 Y 31.3%→18.8%；纯白/纯黑保持 0 彩墨。关键约束：`k` 按原始 CMY 计算，Y 判定加 `y > k` 保护。

### 彩色明亮化 + 降低黑墨占比（2026-12-26 下午，控制台 v4 / 固件同步）
用户反馈彩色打印的图片偏暗沉，要求明亮化并适当减少彩色打印时黑色墨水的添加比例。两条链路同一套公式（控制台 `COLOR_BRIGHT_GAMMA / COLOR_K_RATIO / COLOR_BRIGHT_LUT`，固件 `urf_print.c` 的 `s_bright[256]` 与同名宏，纯 RGB 与 8bpp 灰度都走同一路径）：
- **墨量提亮曲线**：`t' = round(255 * (t/255)^1.10)`（`t` 为 255-R / 255-G / 255-B），中间调墨量减少约 9~14%，印出来更亮；`t=0/255` 不变，纯白不喷墨、纯黑仍是最深。LUT 一次预计算（JS 数组 / 固件 `init_tables` 用 `powf` 生成），逐像素只查表。
- **黑色墨水占比 100% → 78%**：`k = round(min(c0,m0,y0) * 78 / 100)`（`c0/m0/y0` 为提亮后的墨量）；被减掉的灰成分不再由 K 承担，而留给 CMY（`c = min(255,c0*cGain) - k` 等），减轻整片 K 抖动堆叠导致的偏暗发闷。典型数值（旧 → 新）：中灰128 K 127→92、深灰64 K 191→145、纯黑 K 255→199（并补 C56/M48/Y31）；纯红/绿/蓝等高饱和色不受影响（K=0）。
- 三条色彩风格（清冷/标准/偏暖）共用这套明亮化与 K 占比，仅压黄/补青的 `cGain/mGain/yGain/yThr` 保持各自风格值；控制台提示语补充了“中间调略减、黑墨 100%→78%”。
- 版本与固件：控制台页头 `v4 (2026-12-26)`、`sw.js` 缓存 `g2810-console-v4`，单文件 1,458,438 B（SHA-256 `d804d96f…`）；固件 2,451,328 B（SHA-256 `C9008EB672FCFA5ACB243A63D81090932F0E2544EA38D3D354CE1CA0B07180DF`，build/flash rc=0，已烧录 COM12）；`/console` 与本地逐字节一致并含 `v4`、`COLOR_BRIGHT_GAMMA = 1.10`、`COLOR_K_RATIO = 78`；串口监控 15:26 起重新开启（COM12，8 小时）。
- **v5（15:35，用户实测 v4 后要求“再亮一点”）**：两条链路同步上调一档 —— `COLOR_BRIGHT_GAMMA` 1.10→**1.16**、`COLOR_K_RATIO` 78→**70**；页头 `v5 (2026-12-26)`、`sw.js` 缓存 `g2810-console-v5`。单文件 1,458,496 B（SHA-256 `ded6d646…`），固件 2,451,392 B（SHA-256 `AD0E9FAF1D5A566550B3F24D415C3295EBF3BE9CD320A224DFA28D3CE5BF1531`，build/flash rc=0，已烧录 COM12）；`/console` 与本地逐字节一致（含 `v5`、`COLOR_BRIGHT_GAMMA = 1.16`、`COLOR_K_RATIO = 70`）；串口监控 15:36 起重开（COM12，8 小时）。典型墨量（v4 → v5）：中灰128 K 92→80 / C 33→41 / M 22→31 / Y 14→23；深灰64 K 145→127；纯黑 K 199→178（C 56→77 / M 48→69 / Y 31→52）；浅灰200 K 37→30；LUT 值 64→51、128→115、192→183。
- 可调方向：若仍偏暗，继续 `COLOR_BRIGHT_GAMMA` 1.16→1.20~1.22 / `COLOR_K_RATIO` 70→64；若偏淡或深黑发灰，回调 gamma 1.12 / K 75。

### Office 一键转 PDF 本地桥
| 文件 | 作用 |
|---|---|
| `console/office_bridge.py` | Python 内置 HTTP 服务，仅监听 `127.0.0.1:18765`，`/ping` 检测组件、`/convert` 接收原始 Office 文件返回 PDF，CORS `*` |
| `console/convert.ps1` | PowerShell COM 自动化：Word 优先 WPS（`kwps`），Excel 优先 MS Excel（`Excel.Application`，`ket` 兜底，见下方 Excel 版面修复），PPT 优先 WPS（`kwpp`）；Word 导出码 17、Excel `xlTypePDF=0`、PPT `ppSaveAsPDF=32`。**文件须保存为 UTF-8 with BOM + CRLF**，否则 PS 5.1 按 GBK 读中文注释会吞字符导致语法错 |
| `console/启动Office转换桥.bat` | 双击启动常驻桥（有窗口，调试用），窗口关闭即停止 |
| `console/安装转换桥自启.bat` | 一次运行：写入 `HKCU\...\Run` 开机自启（`pythonw` 无窗口后台运行）并立即在后台启动转换桥；`office_bridge.py --install-autostart` |
| `console/移除转换桥自启.bat` | 删除自启项（`--uninstall-autostart`）；`--status` 可查运行/自启状态，`--install-autostart` 已自带防重复启动 |

控制端第二板块提供「PDF / 图片打印、WORD 转换并打印、EXCEL 转换并打印、PPT 转换并打印」四个按钮，并保留「从文件夹导入」与桥在线状态提示。Office 文件转换成功后加入文件列表，由用户核对后手动点「开始打印」送出，防止选错文件直接出纸；「停止打印」按钮可中止后续页发送并取消当前页 HTTP 请求（已进入打印机缓冲的一页可能仍出纸）。PPT 转换不设 `Visible=$false`（PowerPoint COM 禁止隐藏窗口），`Presentations.Open` 使用 `WithWindow=$true`。手机端访问不到 `127.0.0.1`，自动提示改用 WPS「输出为 PDF」。桥的 CORS 响应已加 `Access-Control-Allow-Private-Network: true`，局域网页面（`http://192.168.x.x/console`）访问 `127.0.0.1:18765` 不会被 Chrome/Edge 私有网络策略拦截。

### Excel 转 PDF 版面修复（2026-12-26 16:05，编号 4/5/6 反馈）
- **现象**：Windows 控制台打印 Excel 表格，编号 4（完整打印+纵向）尚可；编号 5（铺满 A4+横向）留白太大；编号 6（完整打印+横向）缩放太小、四边留白多。
- **诊断**：桥导出 Excel 时直接沿用工作簿自带页面设置。实测该表导出的 PDF 为 7 页 **A3 横向**（1190×842pt），表格只占页宽 **63.4%**、页高 86.8%（A3 纸 + 固定 61% 缩放 + 水平居中 + 宽边距），控制台把整页映射到 A4 后无论横/纵都偏小；纵向还因 bbox=63%×87% 触发 1.2 倍 autofit，横向旋转后同样被 autofit 缩放，导致横向两种模式都“缩得厉害”。
- **转换脚本修复**（`convert.ps1` → `Convert-Excel`）：对每个可见工作表统一覆盖页面设置：`PaperSize=9`(A4)、保留原纸张方向（异常值按横向）、`Zoom=$false; FitToPagesWide=1; FitToPagesTall=$false`（1 页宽、高度自动分页，打印标题行沿用工作簿 `Print_Titles`）、左右 0.25in / 上下 0.3in 边距、水平居中、不垂直居中；并把 Excel 的 ProgID 顺序改为 **`Excel.Application` 优先、`ket.Application` 兜底**。原因：① WPS `ket` 用“1 页宽+自动高”导 PDF 会把跨页行从中间截断且下一页丢下半截（第 7 行文本被切、下一页直接从第 8 行开始），MS Excel 按整行分页不丢内容；② `ket` 的 `PageSetup.Scale` 不可写（`Zoom=$true` 报参数异常），无法用固定缩放绕过。脚本需 UTF-8 with BOM + CRLF。
- **验证**（同一 `6d23eb…(2).xlsx`）：转换 13.2 s，PDF 315,050 B、**6 页 842×595pt（A4 横向）**，每页墨迹占 **95% × 89~92%**，第 1 页完整含第 7 行、第 2 页起自动重复表头，分页均在整行之间；`打印测试表格.xlsx` → 1 页 595×842 纵向墨迹 87%×54%；`测试word文档2.docx` 仍走 `kwps` 正常（106,872 B）。按控制台算法模拟：纵向+完整表宽由 76%→**95%** 可打印宽（约 193mm 宽）；横向+完整约 **236×159mm**；横向+铺满约 **249×183mm**（基本铺满，仅有可打印区本身的物理边距）。
- **使用**：无需重启桥/刷新页面，在控制台重新点「EXCEL 转换并打印」重新导出一次 PDF 即可（桥每次调用都执行脚本）；首次 MS Excel COM 冷启动约 10~13 s，属正常。

### 定稿：Excel / PPT 打印参数确认（2026-12-26 16:48，编号 10–13）
- 编号10（Excel 完整打印+横向）、编号11（Excel 铺满A4+横向）：用户确认满意，v6 版式定稿。
- PPT 通路：桥经 `kwpp.Application` 把 pptx 转 PDF（测试PPT 2 页 841.8×547pt，416,902B，6.1s）；控制台横向+完整打印 → 内容页 247.9×146.6mm，铺满A4 → 259.4×153.4mm（不裁内容）；编号12（彩色 完整+横向）、编号13（彩色 铺满A4+横向）实测效果良好，用户确认“保持这样的打印页面参数设置”。
- **最终推荐参数**：PPT → 转换后选「横向」+「完整打印」（铺满A4 对内容偏疏的封面会每边裁约 2.8% 墨迹，不推荐）；Excel → 按表格选横向/纵向 +「完整打印」；Word → 纵向 +「完整打印」；图片 → 按需「铺满 A4」。彩色明亮化 v5（gamma 1.16 / K 70%）定稿。v6 控制台/固件为最终版，不再改动。

### 横向版式修正：纸面居中 + 「铺满 A4」不裁墨迹（2026-12-26 16:25，控制台 v6 / 编号 7–9 反馈）
- **现象**（新 6 页 PDF 实测）：编号7（完整+纵向）正常；编号8（完整+横向）纸张左边空白约 46mm、右边仅 16mm，整块偏右；编号9（铺满A4+横向）表格左右被裁——左侧「序号」整列丢失、右侧「自付比例」部分被切。
- **标定与根因**：按照片量纸（A4 297×210），编号8 墨迹落在纸顶 46.3–282.4mm、编号9 落在 39.9–289.7mm，与模型吻合：官方 Prologue `ESC(p top=70` 使打印从纸顶 **700 行（29.6mm）** 开始，可打印区下沿 6826 行（289.0mm），即物理可打印带 = **700..6826（29.6~289.0mm，高 259.4mm）**。旧代码把内容在 `CONTENT_H=5888` 的容器里居中，容器前又垫 `TOP_MARGIN=240`(10.2mm) → 容器实际占 39.8~289.1mm，等于整体下移 ~16mm：横排时纸上就表现为“左白 46、右 16”。「铺满 A4」把宽轴放大到 4800px（203.2mm）后，高向墨迹被放大到 294.7mm，而容器只有 249.3mm，于是在容器内左右各裁 22.5mm 墨迹（丢列）。
- **修复**（`index.html` → `encodeSource`；控制台 v6，固件重新编译烧录）：
  - 新常量：`PAPER_ROWS=7016`（297mm@600dpi 整张纸）、`PRINT_OFF=700`（Prologue 起始偏移）、`PRINT_MAX=6826`、`DATA_H=6128`（输出总行数，与旧版一致）、`BAND_H=PRINT_MAX-PRINT_OFF=6126`（可打印带高）。行号→物理坐标 = `PRINT_OFF + 行号`。
  - **完整打印（fit / autofit）**：纵向高度改用 `DATA_H=6128` 计算（内容比旧版大约 4%）；落位改成「墨迹在整张 A4 纸内居中」（`(7016 - 墨迹高)/2 - 700`，再 clamp 到可打印带）；autofit 去掉原来的「上提 260 行」（纸面居中成为新基线）。
  - **铺满 A4（cover）**：文档类（PDF/文本，调用时传 `opts.doc`）以墨迹包围盒算 `fitK = min(w/bbw, h/bbh)`、`covK = max(...)`；若 cover 要裁掉的墨迹每边超过 `COVER_CROP_MAX = 0.035`（3.5%），自动退为 **「刚好铺满且不裁墨迹」（fitK）**——本表即此情况，`序号`、`自付比例` 保留；图片仍保持原「整页裁边铺满」不变。
  - **横向**不再单独设偏移规则：旋转 90° 后走同一套落位，左侧留白只剩纸张上端物理死区 29.6mm + 少量居中余量，不再叠加容器偏移。
  - 提示语/版本：按钮提示更新为「文档若会被裁掉文字/表格内容，则自动退为刚好铺满、不裁内容，图片仍整页裁边铺满」；页头 `v6 (2026-12-26)`，`sw.js` 缓存名 `g2810-console-v6`。
- **仿真结果**（`final_xl.pdf` 6 页 842×595pt，按控制台算法逐步复算）：横排完整墨迹 **162.9~169.6 × 246.0mm**，纸上 left≈29.6 / right≈21.3 / 上下 20~27mm（旧 46.3/16.5）；横排铺满 **171.8~178.8 × 259.4mm**，left 29.6 / right 8.0、**内容完整不裁**（旧每边裁 22.5mm）；纵向完整 **192.7 × 127.7~132.9mm**，上下各 ≈83mm（旧 97.7/71.9）。
- **打包/烧录**：单文件控制台 1,460,976 B（SHA-256 `6d09f384005a9efd…`）；固件 2,453,872 B（SHA-256 `60a93b7c717e1e7b…`）已烧录 COM12；`/console` 200 与本地逐字节一致且含 `v6`。

### 控制台内置到设备 + 缓存修复（2026-12-26 凌晨）
- **控制台内嵌**：`main/console.html`（即 `G2810手机打印控制端_单文件版.html` 的拷贝）通过 CMake `EMBED_TXTFILES` 打进固件，`prov_portal.c` 新增 `GET /console`（及 `/console.html`）直接输出，带 `Cache-Control: no-store`，固件更新即页面最新。局域网任意设备访问 `http://192.168.x.x/console` 即可打开控制台，不再需要传 HTML 文件。根路径 `/` 仍是 Wi-Fi 配网门户，已加「打开打印控制台」按钮与说明。
- **旧页面缓存导致“开始打印提示请先导入图片或文档”**：`sw.js` 原为 cache-first 且缓存名固定 `g2810-console-v1`，浏览器（尤其安装过的 PWA）一直执行旧版 `index.html`（`btnPrint.onclick=doPrint` 直接收到 MouseEvent 的旧 bug，队列为空即报“请先导入”）。修复：缓存名升到 `g2810-console-v2`，页面导航/`index.html` 改为网络优先，其余资源 cache-first；两版控制台页头显示 `v2 (2026-12-26)` 便于确认版本。
- **控制台链路补「自动裁白边放大」（2026-12-26 01:35，对比编号 10/11）**：用户并排对比发现 Windows 控制台打印（编号 11，Word→PDF→浏览器控制台→631）比 Mac 系统打印（编号 10）小一圈，四周留白多。原因：AirPrint 6631 链路由固件 `urf_print.c` 做 bbox 裁边放大，而控制台链路是浏览器 JS 自己生成 BJRaster3 直发 631，整页 PDF（含 Word 2~3 cm 页边距）按 contain 塞进可打印区，正文只占 ~6 成宽。修复：`index.html` 的 `encodeSource` 新增与固件同款的 `contentBBox()` + 自动排版：非白包围盒（任一通道 <245）占比 `30%~92%` 宽且 `38%~92%` 高时，只印包围盒并按「整页 A4 自然映射比例 k0」的 1.2 倍放大（上限可打印区 96%），居中后 `dy -= 260` 上提（`AF_*` 常量与 `urf_print.c` 一致）；「铺满 A4」模式不自动裁；PDF 渲染分辨率 `scale = min(4.0, 2600/base.width)`（A4≈2380×3368，约 288dpi，放大后文字仍清晰）。按 76%w×81%h 的 Word 正文估算与固件结果一致（3732×5625）。单文件版与固件 `console.html` 重新打包（1,451,962 B，SHA-256 `7ed25f51…`），新固件 2,442,256 B，SHA-256 `58F7A20E1D2FA446782FB684F05B9C5EFE2CBC3A01DF6F376CCDDF9244CB106A`，已烧录 COM12 并核对 `/console` 下载内容与本地逐字节一致。
- **版式定稿：1.2 倍 + 上提 260 行（2026-12-26 01:45 编号 12 确认）**：Windows 控制台重测同一份 Word（编号 12），页面设置与缩放正常，与 Mac 系统打印（编号 10）观感一致；用户确认 Mac 端纸顶留白保持现状即可，**两条链路均保持 `1.2 倍`（`AUTOFIT_SCALE/AF_SCALE=120`）、`96%` 上限、`上提 260 行`（`AUTOFIT_RAISE/AF_RAISE=260`）不再改动**，作为基线版式。
- **控制台 v3（2026-12-26 01:48）**：
  - 打印设置里「彩色（已验证）」「黑白（已验证）」改为「彩色」「黑白」；
  - 新增「打印范围」两组按钮：**全部打印**（默认）/ **打印特定页**；选「打印特定页」后出现页码输入框，支持 `2`、`1,3-5`、`1，3～5`、`1 3 5`、`5-3`（自动反向）等写法，中文逗号/顿号/波浪线/空格均可；按列表顺序连续编号（第 1 个 PDF 的第 1~n 页，再第 2 个文件……，图片/文本各算 1 页），输入时下方实时提示「列表共 N 页（各文件页段）；当前将打印 M 页：…」，页码越界或格式错即时标红并在点打印时拦截；PDF 只渲染所选页，进度条按所选页数计算；
  - 页头版本号升为 `v3 (2026-12-26)`，`sw.js` 缓存名升到 `g2810-console-v3`；单文件版/固件 `console.html` 重打包为 1,457,549 B（SHA-256 `7cabd24a…`），新固件 2,447,840 B（SHA-256 `CEE01C2E255C2FC0B078DF28B6DC08C1D51DB347EDDABDB55D86E3D3E2648742`），已烧录 COM12；`/console` 下载内容与本地逐字节一致，页码解析与选页计划在 Node 中做了单元验证（`1,5-6` → `a.pdf:1 / b.jpg / c.pdf:1` 等）。
  - 待明天：在 Windows / Mac / iPhone 上分别测试 **Excel 与 PPT** 经转换桥 / 系统打印的效果（宽表格注意选「横向」）。
- **Windows 使用说明**：Windows 的 Word/WPS 系统打印列表不会发现 AirPrint 设备（不走 `_universal`）；旧的 USB「Canon G2810 series (副本1)」因打印机已改接 ESP32 显示脱机属正常，可删除。Windows 统一用浏览器打开 `http://192.168.x.x/console`（或本地控制端文件）→ Office 按钮（转换桥开机自启后免手动启动）→ 核对列表 → 开始打印。
- **转换桥转换失败排查（2026-12-26 01:2x）**：用户点「WORD 转换并打印」报 `convert failed:`（空原因）。定位过程：`office_bridge.py` 原来只把 `convert.ps1` 输出丢弃到控制台/捕获的 stdout；直接复现时 stdout、stderr 均为空、返回码 5（拒绝访问）、PDF 未生成。结论：**转换桥进程若被受限环境（自动化沙箱等）以后台子进程方式拉起，其再创建 PowerShell/Word 子进程会被拒绝（rc=5）**，所有转换必失败；由资源管理器/开机自启（`HKCU\...\Run`）/批处理窗口直接启动则正常。加固：① `office_bridge.py` 写 `bridge.log`（同目录，256KB 轮转），启动/转换/失败明细都入日志；② `convert.ps1` 新增 `-StatusFile`，结果先写状态文件、再输出 stdout（无控制台宿主 stdout 会丢）；③ 调用 `powershell.exe` 改用绝对路径 `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe`，`stdin=DEVNULL`、`CREATE_NO_WINDOW`；④ `pythonw` 无控制台时 `print` 会抛错，日志与启动横幅改用安全输出；⑤ 保留 `GET /diag`（返回 cwd/ps_echo）用于确认桥能否正常派生子进程。**重启转换桥必须由用户在桌面双击「安装转换桥自启.bat」（推荐，无窗口+开机自启）或「启动Office转换桥.bat」**，不要让自动化工具后台拉起后再测试。新版验证：直连脚本与桥内调用均返回 `OK|kwps.Application|106872`。

## 十、系统直打（AirPrint / URF，第 ④ 步，2026-12-25）

目标：iPhone / iPad / Mac 的文档查看界面点「打印」即可在打印机列表看到 **Canon G2810**，无需再进控制端页面。实现为 ESP32 内置一个纯明文 IPP over HTTP 服务（**端口 6631**），接收 Apple Raster（`image/urf`）流式解码并重编码为 BJRaster3 直送打印机。

### 链路
```
iPhone/Mac 系统打印（AirPrint，image/urf）
  │ HTTP POST /ipp/print（支持 Expect: 100-continue、chunked、keep-alive）
  ▼
ESP32-S3 AirPrint 服务 :6631（airprint_server.c）→ URF 流式解码（urf_print.c）→ BJRaster3
  │ 全局作业锁 print_job_lock()（与 631 旧 IPP 互斥）
  ▼
USB → G2810
```

### 关键实现
| 项 | 说明 |
|---|---|
| mDNS | 实例 `Canon G2810`，服务 `_ipp._tcp` 端口 6631，子类型 `_universal`（iOS/macOS 发现硬条件）与 `_print`（Mopria） |
| TXT | `rp=ipp/print`、`pdl=application/octet-stream,image/urf`（不含 pdf）、`URF=V1.4,CP1,PQ3-5,RS600,SRGB24,W8,IS1,MT1`、`product=(Canon G2810)`、`usb_MFG/usb_MDL`、`UUID`、`kind=document,photo`、`PaperMax=legal-A4`、`mopria-certified=1.3`、`print_wfds=T`、`air=none` |
| 加密 | 明文 HTTP，不广播 `_ipps`、不写 `TLS=`（iOS/macOS 局域网可用；`air=none`） |
| IPP | 支持 Get-Printer-Attributes、Validate-Job、Print-Job、Create-Job/Send-Document、Cancel-Job、Get-Job-Attributes、Get-Jobs；HTTP 恒 200，状态在 IPP 头内；`document-format` 仅 `image/urf` |
| URF 解码 | 文件头 `UNIRAST\0` + pages；32B 页头（`bpp` 8 灰度 / 24 RGB）；行 run 解码（`0x80` 行尾白填、<0x80 重复、>0x80 字面量）+ 行重复 `repeat`；逐行读不缓存整页 |
| 版面 | 源图 contain 等比居中到 4800×5888 内容区（顶部 240 行空白 + 底部补白），x 最近邻映射 `xmap` |
| 自动裁边放大 | 整份文档先缓存到 PSRAM（上限 4 MB）扫描内容包围盒；内容框宽 30~92% 且高 38~92% 时，裁到内容框按 **1.2 倍**等比放大（`AUTOFIT_SCALE=120`；若超可打印区 96% 则收缩到该上限），并在居中基础上向纸顶再上提 **260 行**（约 11 mm，相当于两行正文高度）；既处理 iOS「小页放置」（60%×56%），也把扫描全能王等常规 A4 文档（85%×85%）放大；末页半截内容（高 <38%）与满幅图片（>92%）不触发；超过 4 MB 自动退回流式不裁边 |
| 单色 | 8bpp 直接灰度或 24bpp 亮度 `(2126R+7152G+722B+5000)/10000`；4×4 Bayer 抖动 → K 位平面取反（与前端 `rgbRowToBjr` 等价） |
| 彩色 | 24bpp；先查表提亮 `s_bright[255-R/G/B]`（gamma 1.16），C×1.06 / M×0.97 / Y×0.90（清冷档），K 只承担 70% 灰成分 `k = round(min(c0,m0,y0)*70/100)`，其余留给 CMY；C/M 2bpp 3 级、Y/K 1bpp，`y > k && (y-k)/255+d >= 0.56` 保护；8 行一组 C/M/Y/K 四个 `ESC(F` 块 |
| 队列/取消 | 作业表 6 槽（pending/processing/canceled/aborted/completed）；`print-color-mode=monochrome` 强制单色；Cancel-Job 置 `s_cancel`，下一行检查中止 |
| 并发 | 自写 TCP HTTP（`esp_http_server` 不支持 chunked 请求体与 100-continue）；最多 8 连接（iOS 打印时会同时开 5～7 条），accept 任务 + 每连接任务（栈 10 KB，PSRAM 允许外置）；响应按 `requested-attributes` 过滤（`media-col-database` 仅点名时返回） |
| 资源 | 行缓冲 `MAX_SRC_W×3=15600 B`、xmap、`POOL` 28800 B 等优先 PSRAM |

### 真机联调修过的四个坑（2026-12-25 深夜）
1. **macOS 单色两侧黑竖带**：Mac 发 4960×7015、600dpi URF，A4 等比缩放后左右各 318 px 补白；`encode_mono_row` 把 `xmap==0xFFFF` 的补白当 0（取反后变全墨）。改为补白按纯白（不喷墨）处理，顺带单色空边压缩更快。真机复测 Mac 单色页黑带消失。
2. **iPhone 反复只发 `Get-Printer-Attributes`、点打印无反应**：iOS 的 PrintKit 点名要求 `printer-input-tray`、`printer-output-tray`、`finishings-*`、`document-password-supported` 等属性，旧响应缺失且不按 `requested-attributes` 过滤，iOS 因此一直重查不进入作业。补全属性（`printer-input-tray` 对应 `media-source=main`、`printer-output-tray` 对应 `face-up`、`finishings-default/supported=none`、`document-password-supported=0`、`document-format-preferred=image/urf`、`media-ready`）、`printer-uri-supported` 回显请求 URI、`job-creation-attributes-supported` 加 `finishings`，并按请求过滤。
3. **打印中误报 offline**：`usb_printer_ready()` 原先要抢 USB 互斥锁，打印期间抢锁超时会返回 `printer-state=5/offline-report/accepting=false`（日志表现为 `body=3870`），iOS 看到 offline 拒发作业。改为无锁只读在线标志 `s_usb_up`（由任务在枚举/卸载时更新）。
4. **mDNS 只广播 `_print` 缺 `_universal`**：`mdns_instance_name_set()` 异步，`mdns_service_add(NULL,...)` 用默认主机名抢先注册，首个子类型添加失败；改为 `mdns_service_add(AIRPRINT_INSTANCE, ...)` 显式实例名。

### 自动裁白边与版面统一（2026-12-26 凌晨）
问题：同一份文档用 iPhone 系统「打印」时，URF 里内容只占 60%w×56%h 且偏左上（类似 A5 按实际大小放在 A4 上），出纸比扫描全能王（85%w×85%h）明显小一圈；而当前 0.839 的整页 contain 缩放是硬件可打印高度（5888 行）的极限，无法靠调大全局比例解决。

方案：`urf_print.c` 改为两遍处理（先 PSRAM 缓存 URF 再扫描包围盒，再正式输出）：内容框满足 `30% ≤ w ≤ 92% && 38% ≤ h ≤ 92%` 时按内容框裁切、等比放大并居中输出；否则保持整页 contain。阈值下限防止半截末页被过度放大，上限 92% 防止满幅/满版图片被裁切；超过 4 MB 的 URF 自动退回流式不裁边。

真机日志（2026-12-26）：
- job 5（00:31，iPhone 系统打印）：`content bbox 60%w 56%h` → 初版 `autofit -> 4304×5652 at (248,118), fill 96%`（约 1.43 倍），出纸（用户编号 5）内容由偏小变为铺满页面，但用户反馈**偏大、底部偏紧**；
- job 6（00:32，扫描全能王）：`content bbox 85%w 85%h` → 初版阈值 78% 未触发，仍按 `4163×5888` 输出（用户编号 6），偏小约 20%；随后上限放宽到 92%；
- 按用户要求二次调整：放大倍率由“铺满 96%”（约 1.43 倍）降为 **1.2 倍**（`AUTOFIT_SCALE=120`，超出可打印区 96% 时自动收缩），并在居中基础上向纸顶方向上提 **260 输出行**（`AUTOFIT_RAISE=260`，600 dpi 约 11 mm ≈ 1.2 倍排版下两行正文高度；`dy` 不足时置 0）。
- 本地 `airprint_test.mjs` 验证：`small`（60%×56%）→ `autofit -> 3613×4741 at (593,313), scale 120%, raise 260 rows`，15.2 s；`doc`（85%×85%）→ `autofit -> 4003×5649 at (398,0), scale 94%`（受 96% 上限约束，约 1.13 倍），13.4 s，均 `job-state=9 job-completed-successfully`。

### 实测结果（2026-12-26 凌晨，均已用户确认出纸）
| 端 | 版本/方式 | 结果 |
|---|---|---|
| Mac（macOS） | 4960×7015 URF，单色 8bpp | 重打一页，**两侧黑竖带消失，正常出纸**（用户确认） |
| iPhone（iOS） | 扫描全能王文档，彩色 24bpp 4960×7015 → `fit 4163×5888` | 18.2 s，`job 2 finished: ok` |
| iPhone（iOS） | 同一文档改黑白 8bpp | 14.5 s，`job 3 finished: ok` |
| iPhone（iOS） | 系统「打印」直接打印文档 | **用户确认可直接打印** |
| Windows（控制台链路） | Word → 转换桥 PDF → `/console`（自动裁边放大 1.2 倍、上提 260 行） | 编号 11 偏小（修复前）→ 编号 12 **页面设置与缩放正常**（用户确认，作为基线） |

### 交付与验证
- 新增源码：`main/urf_print.c/.h`、`main/airprint_server.c/.h`；改动：`mdns_adv.c`、`usb_printer.c/.h`（`print_job_lock/unlock/busy`）、`ipp_server.c`（631 旧服务也取作业锁）、`CMakeLists.txt`、`app_main.c`（启动顺序 usb→ipp631→airprint→mdns）、`sdkconfig*`（`LWIP_MAX_SOCKETS=16`、`SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`）。
- 烧录固件（最新，控制台 v5 + 彩色再提亮）：`build/g2810_ipprint_bridge.bin`，2,451,392 B，SHA-256 `AD0E9FAF1D5A566550B3F24D415C3295EBF3BE9CD320A224DFA28D3CE5BF1531`（含自动裁白边放大 1.2 倍、上提 260 行、彩色墨量 gamma 1.16 + K 占比 70%、内嵌 `/console` v5 控制台：页码选择 + 去掉“已验证”；已烧录 COM12，工作区 `firmware/` 已同步源码（含 `main/console.html`、`main/urf_print.c`）与 bin）。前一版（v4，gamma 1.10 / K 78%）固件 2,451,328 B SHA-256 `C9008EB6…07180DF`。
- PC 模拟 iOS 测试脚本 `（本地测试脚本）`（`node airprint_test.mjs mono|color|chunked|attrs|multipage|small|doc [host]`，自带 IPP 编码与 URF 样本生成器；`small` 模拟 60%×56% 系统打印小页，`doc` 模拟 85%×85% 常规文档）：单色 Print-Job 17.7 s、彩色 Print-Job 32.3 s、Create-Job+Send-Document(chunked+100-continue) 17.7 s、`small` 15.2 s、`doc` 13.4 s，均 `ipp-status=0`、`job-state=9 job-completed-successfully`。另有 `（本地测试脚本） <host> <属性列表|all>` 验证按 `requested-attributes` 过滤。
- mDNS 查询脚本 `（本地测试脚本）`、`（本地测试脚本）`（需在脚本里把 `IFACE` 改为本机 WLAN 网卡 IP，避免 VPN 虚拟网卡抢组播）。实测应答含 `PTR _ipp._tcp.local`、`PTR _print._sub._ipp._tcp.local`、`PTR _universal._sub._ipp._tcp.local`、`SRV Canon G2810._ipp._tcp.local → port=6631 g2810print.local`、`TXT`、`A g2810print.local → 192.168.x.x`。
- 踩坑：`mdns_instance_name_set()` 异步生效，`mdns_service_add(NULL, ...)` 会先以默认主机名注册服务，紧接着按 `Canon G2810` 调 `mdns_service_subtype_add_for_host` 报 `ESP_ERR_NOT_FOUND`（启动日志 `subtype _universal: ESP_ERR_NOT_FOUND`，结果只广播了 `_print` 子类型，iPhone 完全发现不了）。修复：添加服务时显式传实例名 `mdns_service_add(AIRPRINT_INSTANCE, ...)`。

### iPhone / Mac 使用步骤
1. 手机/电脑连与 ESP32 相同的 Wi-Fi `家里的 Wi-Fi`。
2. 在 Safari / 文件 / 备忘录 / 微信内置预览等任意可打印界面点「分享 → 打印」（Mac：⌘P）。
3. 「打印机」列表应出现 **Canon G2810**（首次选择后系统会请求一次 IPP 属性，约 1–2 s）；选纸张 A4、黑白或彩色、份数 1，点「打印」。
4. 设备约 15～35 s 后出纸（文字类文档约 15～20 s，彩色或图片类更久）；若纸张中途取消，在系统打印队列里取消即可中止后续数据。

### 已知限制
- 只支持 `image/urf`：系统打印时 iOS/macOS 会把照片、Safari 网页、文件、邮件、Office 文档自动栅格化成 URF 发给打印机，无需打印机支持 PDF；但第三方 App 若强行指定 `application/pdf` 会收到 `0x040A 不支持的文档格式`。
- 份数固定 1（`copies-supported=1..1`）、单面、不双面、不缩放/装订；需要多份时在系统里逐份发送。
- 无 TLS；部分企业 Wi-Fi 或强制 AirPrint over TLS 的环境不适用。
- 方向由发送端栅格化决定，`orientation-requested` 仅作属性应答，不参与旋转。
- 打印期间旧 631 控制端会排队等待（共用作业锁），状态接口 `/api/status` 的 `usb_ready` 在发送期会短暂抖动属正常。

---

## 十一、定稿与开源（2026-12-26 17:17）

- **外网远程打印：明确不做**。曾评估「端口转发+DDNS」「Tailscale/ZeroTier 异地组网」「ESP32 主动连云端中继」三条路线，因控制台无鉴权/无 TLS、依赖公网 IP 或常开设备、维护成本高，决定不实施；本项目定位为「可信家庭局域网内的 AirPrint + 网页控制台」。
- **定稿功能**：AirPrint（6631，URF，自动裁白边 1.2 倍/0.96 上限，彩色 gamma 1.16 + K 70%）、控制台 v6（纸面居中、铺满 A4 文档不裁墨迹、特定页、横向、彩色 v5）、Windows 本地 Office 桥（Excel 强制 A4+1 页宽、PPT 保留比例）、安卓浏览器控制台图片/PDF 直打。
- **最终实测样张**：Excel 横向完整/铺满（编号 10/11）、PPT 彩色完整/铺满（编号 12/13）、Android 浏览器控制台图片打印（17:03 确认正常）全部通过。
- **开源仓库结构**：`firmware/`（ESP-IDF v5.4.0 工程，含内嵌 `main/console.html`）、`console/`（脱敏后的控制台源文件，默认地址改为从 `location.hostname` 推断）、`bridge/`（Windows 转换桥）、`prebuilt/`（v6 预编译 app + 首次烧录用 bootloader/分区表 + 控制台单文件）、`tools/`（`build_console.py`、`serial_monitor.py`）、`docs/DESIGN.md`。已去除个人 Wi-Fi 名称、私人路径与固定设备 IP 文案。
- **开源构建产物**：单文件控制台 1,461,317 B（SHA-256 `51ad014816e6e385…`）；固件 app 2,454,256 B（SHA-256 `8a3deecd3a16a8d2…`）。设备上已烧录的同功能 v6 固件（2,453,872 B）为个人版，仅文案/回退常量差别，功能一致。
