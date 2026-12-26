# Canon G2810 × ESP32-S3 无线打印桥（AirPrint + 网页控制台）

把 **Canon PIXMA G2810**（G2010 系列，USB `04A9:183A`）这种普通 USB 打印机，通过一块 **ESP32-S3-WROOM-1-N16R8** 变成局域网无线打印机：

- **iPhone / iPad / Mac**：系统「打印」里直接发现 **Canon G2810**（AirPrint / `image/urf`），无需装 App；
- **任意手机 / 电脑浏览器**：打开 `http://<设备IP>/console` 即可使用内置控制台打印 **图片 / PDF / TXT**，支持彩色/黑白、纵向/横向、完整打印/铺满 A4、指定页码、自动裁白边放大；
- **Windows 电脑**：附带本地转换桥（Word/WPS/Excel/PPT → PDF 一键打印），浏览器控制台点按钮即可把 Office 文档转成 PDF 后直接出纸。

> 仅供个人学习与自有设备互操作使用。本项目与 Canon 官方无关，详见文末声明。

---

## 效果预览

**手机 / 电脑控制台**（`http://<设备IP>/console`，v6）

<p align="center"><img src="docs/images/console.png" width="340" alt="G2810 手机控制台"></p>

**A4 打印效果**（测试 PPT · 横向 + 完整打印；按 v6 版式算法生成的落位示意，内容自动居中、不裁边）

<p align="center"><img src="docs/images/print-preview.png" width="820" alt="A4 打印效果示意"></p>

---

## 功能一览

| 能力 | 说明 |
|---|---|
| AirPrint（系统直打） | 6631 端口 IPP over HTTP + mDNS 广播，iPhone/iPad/Mac 系统打印菜单直接出现 `Canon G2810`，彩色/黑白、A4、多页均可 |
| 内置网页控制台 | 固件内嵌单文件控制台（`/console`），手机/电脑浏览器打开即用，完全离线、无外部依赖 |
| 图片 / PDF / TXT | 浏览器端生成光栅数据经 IPP 631 发到设备；PDF 用 pdf.js 渲染，支持多文件、多页、页码选择（`1,3-5`、`2` 等） |
| 版面与缩放 | 纵向 / 横向（旋转 90° 输出，出纸后转纸阅读）、完整打印 / 铺满 A4；PDF/文本自动识别白边并按 1.2 倍放大居中 |
| 色彩 | 黑白（单色 K）/ 彩色（CMYK 四平面）；彩色默认「清冷」风格；墨量 gamma 1.16、黑色墨水占比 70%，明亮不闷 |
| 精确指定页 | 「打印特定页」支持 `2`、`1,3-5`、`1，3～5`、空格、反向 `5-3`，实时提示对应列表页数 |
| Office 一键打印（Windows） | 本地转换桥（`127.0.0.1:18765`）：Word/WPS、Excel、PPT 经 COM 导出 PDF 后自动加入列表；Excel 强制 A4 + 1 页宽缩放、PPT 保留原比例 |
| 配网 | 首次开机开放热点 `G2810-Print-Setup`（`192.168.4.1`）网页配网，凭据存 NVS；之后自动连路由器 |

## 支持平台与用法

| 设备 | 推荐用法 | 备注 |
|---|---|---|
| iPhone / iPad / Mac | 系统打印菜单（AirPrint） | 自动发现 `g2810print.local`（mDNS） |
| Android 手机 | 浏览器打开 `http://<设备IP>/console` →「PDF / 图片打印」 | 安卓系统打印服务只认 PDF/PWG-Raster/PCLm，**不兼容 AirPrint URF**，不会在系统菜单出现；控制台路径已实测可用 |
| Windows 电脑 | 浏览器打开 `http://<设备IP>/console`；Office 文档先运行转换桥 | 转换桥仅监听本机 `127.0.0.1`，手机端访问不到属正常，手机端请先用 WPS 导出 PDF 再上传 |
| 远程（外网）打印 | **不支持**（本项目明确不做） | 出于安全与复杂度考虑，不提供端口映射/云端中继方案 |

## 已验证环境

- ESP32-S3-WROOM-1-N16R8（16 MB Flash / 8 MB Octal PSRAM），ESP-IDF **v5.4.0**
- Canon PIXMA G2810（USB Printer Class 0x07，`04A9:183A`，U 盘式连接需接开发板 **原生 USB OTG / 左侧口**）
- 2.4 GHz Wi-Fi（ESP32-S3 仅支持 2.4 GHz）
- iPhone / iPad（AirPrint）、macOS、Android Chrome、Windows + WPS Office / Microsoft Office 2021 均已真机验证

> ⚠️ 只在本人的 G2810 上做过完整标定（BJRaster3 几何、色彩、AirPrint）。同系列其他机型（如 G2010/G2811）理论上接近但**未经验证**；不同固件版本打印机的 `ESC ( p` 几何校验可能不同，请自行测试。

## 仓库结构

```
.
├─ firmware/                 ESP-IDF 工程（目标 esp32s3）
│  ├─ CMakeLists.txt
│  ├─ sdkconfig.defaults     关键配置（PSRAM、HTTP 头长度、TCP 窗口等）
│  ├─ partitions.csv         16MB 分区（factory + ota_0/ota_1）
│  └─ main/
│     ├─ app_main.c          启动顺序：USB Host → IPP:631 → AirPrint:6631 → mDNS
│     ├─ usb_printer.c/.h    USB Host Printer Class 驱动（EP_OUT 0x01 / EP_IN 0x82）
│     ├─ ivec.c/.h           Canon IVEC V1 会话（PowerOn/StartJob/…/EndJob）
│     ├─ bjr520.c/.h         BJRaster3 / BJR520 帧与校验
│     ├─ urf_print.c/.h      AirPrint URF 流式解码 → BJRaster3（含自动裁白边放大/彩色明亮化）
│     ├─ airprint_server.c/.h AirPrint IPP 服务（:6631，image/urf）
│     ├─ ipp_server.c/.h     旧版 IPP 服务（:631，application/octet-stream，供网页控制台）
│     ├─ prov_portal.c/.h    Wi-Fi 配网热点与 HTTP 门户、/console 页面托管
│     ├─ mdns_adv.c/.h       mDNS 广播（_ipp._tcp + _universal/_print 子类型）
│     └─ console.html        由 console/ 打包生成的单文件控制台（内嵌到固件）
├─ console/                  网页控制台源文件（离线 PWA）
│  ├─ index.html             页面与打印逻辑（BJRaster3 编码、PDF/图片渲染、版面计算）
│  ├─ pdf.min.js / pdf.worker.min.js   Mozilla pdf.js（Apache-2.0）
│  ├─ sw.js / manifest.json  Service Worker 缓存（网络优先）与 PWA 清单
├─ bridge/                   Windows Office → PDF 本地转换桥
│  ├─ office_bridge.py       零第三方依赖的本地 HTTP 服务（127.0.0.1:18765）
│  ├─ convert.ps1            Word/Excel/PPT COM 自动化导出 PDF（注意 UTF-8 with BOM）
│  └─ 启动Office转换桥.bat / 安装转换桥自启.bat / 移除转换桥自启.bat
├─ prebuilt/                 预编译固件与可直接打开的离线控制台
│  ├─ g2810_ipprint_bridge.bin        app 镜像（烧录到 0x10000）
│  ├─ boot/                           首次烧录用的 bootloader / 分区表 / ota_data
│  ├─ console.html                    单文件控制台（浏览器打开即可连设备打印）
│  └─ SHA256SUMS.txt
├─ tools/
│  ├─ build_console.py       重新打包 console/ → firmware/main/console.html
│  └─ serial_monitor.py      可选的串口日志监控脚本（需 pyserial）
├─ docs/
│  ├─ DESIGN.md              协议逆向、BJRaster3 格式、标定数据与全部踩坑记录
│  ├─ RELEASE_v6.0.md        v6.0 发布说明（可直接粘贴到 GitHub Release）
│  └─ images/                README 效果预览图（控制台截图 / 打印版式示意）
├─ LICENSE                   MIT
└─ README.md
```

## 硬件与接线

| 项目 | 说明 |
|---|---|
| 主控 | ESP32-S3-WROOM-1-N16R8 开发板（16 MB Flash / 8 MB PSRAM） |
| USB | G2810 的 USB-B 连到 ESP32-S3 的 **USB Host / OTG 口**（GPIO19=D−、GPIO20=D+）；G2810 自带电源，ESP32 只需 5V 供电 |
| 串口 | GPIO43/44（UART0）经板载 CH340 用于日志与烧录（示例 COM12，115200） |
| 重要硬件坑 | 部分开发板背面有 `IN-OUT` / `USB-OTG` 焊盘（J4），**必须短接**，否则 OTG 口 VBUS 不供电、G2810 枚举失败 |
| 红线 | 勿复用 GPIO26~32(Flash)、33~37(PSRAM)、0/3/45/46(strapping)、39~42(JTAG) |

> 接线前请把 G2810 的 USB 线从电脑拔下；同一时间只能有一个 USB 主机。

## 烧录预编译固件（不需要编译环境）

`prebuilt/` 提供 v6 定稿固件（与仓库源码一致，仅界面文案脱敏）。

**首次烧录**（写入 bootloader + 分区表 + app，16 MB Flash）：

```bash
pip install esptool
esptool.py --chip esp32s3 -p COM12 -b 460800 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0     prebuilt/boot/bootloader.bin \
  0x8000  prebuilt/boot/partition-table.bin \
  0xf10000 prebuilt/boot/ota_data_initial.bin \
  0x10000 prebuilt/g2810_ipprint_bridge.bin
```

**仅升级 app**（已烧过同分区表固件时）：

```bash
esptool.py --chip esp32s3 -p COM12 -b 460800 write_flash 0x10000 prebuilt/g2810_ipprint_bridge.bin
```

校验：`prebuilt/SHA256SUMS.txt`。

## 从源码编译

环境：ESP-IDF **v5.4.0**（需安装 `espressif/mdns` 组件，`idf.py` 会自动下载），目标 `esp32s3`。

```bash
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p COM12 flash monitor
```

- 第一次编译会按 `sdkconfig.defaults` 生成 `sdkconfig`（已启用 8 MB Octal PSRAM、HTTP 头 2048 B、TCP 窗口等关键项，**不要删除**）。
- 修改了 `console/` 下的网页后，在仓库根目录运行 `python tools/build_console.py`，重新生成 `firmware/main/console.html` 再编译。

## 首次配网与使用

1. 烧录后重启，ESP32 开启开放热点 **`G2810-Print-Setup`**（`192.168.4.1`）。
2. 手机/电脑连接该热点，浏览器打开 `http://192.168.4.1`（或 `http://192.168.4.1/console`），选择家里的 **2.4 GHz Wi-Fi** 并输入密码保存。
3. 串口日志会打印 `STA got ip: 192.168.x.x`（也可在路由器后台找设备名 `g2810print` / `Canon G2810`）。
4. 手机/电脑回到同一 Wi-Fi：
   - **iPhone/iPad/Mac**：系统打印列表出现 `Canon G2810`；
   - **任意浏览器**：打开 `http://<设备IP>/console`（设备会自动填好当前 IP），点「测试连接」显示 Wi-Fi / USB 就绪即可打印。
   - 首页 `http://<设备IP>/` 是配网门户，可随时重新配网或点「打开打印控制台」。

### 网页控制台

- **PDF / 图片打印**：选图片（可多选）、PDF、txt；可在下方改色（黑白/彩色）、风格（清冷/标准/偏暖）、缩放（完整打印 / 铺满 A4）、方向（纵向/横向）、打印范围（全部 / 特定页）。
- **版式自动优化**：PDF / 文本（以及图片）会自动识别白边，在内容占页面 30~92% 宽且 38~92% 高时，按内容框放大 1.2 倍并居中（与 AirPrint 固件侧算法一致）；「铺满 A4」对会裁掉内容的文档（每边墨迹 >3.5%）自动退回「刚好铺满不裁内容」，图片仍按整页裁边铺满。
- **横向**：把内容旋转 90° 印在纵向 A4 上，出纸后把纸顺时针转过来阅读；适合宽表格/PPT/横图。
- **打印特定页**：按列表顺序连续编号，支持 `2`、`1,3-5`、`1，3～5`、`5-3` 等写法，输入时页面实时提示对应文件与页数。
- **手机端提示**：「○ 本地转换桥未启动（手机端走导出 PDF）」只是状态提示——转换桥只在 Windows 电脑本机运行，不影响图片/PDF 直接打印。

### 推荐参数（经验定稿）

| 文件 | 转换方式 | 方向 | 缩放 | 说明 |
|---|---|---|---|---|
| Excel 表格 | 「EXCEL 转换并打印」（Windows） | 宽表选横向，窄表选纵向 | 完整打印 | 转换桥会强制 A4 + 1 页宽 + 窄边距；横向能明显放大宽表 |
| PPT | 「PPT 转换并打印」（Windows） | **横向** | **完整打印** | 铺满 A4 对内容偏疏的封面会每边裁约 3% 墨迹，不推荐 |
| Word | 「WORD 转换并打印」（Windows） | 纵向 | 完整打印 | 手机端可先在 WPS 里「输出为 PDF」再上传 |
| 图片 / PDF | 直接「PDF / 图片打印」（所有平台） | 按需 | 照片用铺满 A4，文档用完整打印 | 手机浏览器可直接从相册选图 |

### AirPrint（iPhone / Mac）

连同一 Wi-Fi，在任意可打印界面点「分享 → 打印」（Mac：⌘P），打印机列表选 **Canon G2810**。首次会拉取一次属性（1~2 秒）；打印耗时约 15~35 秒（图片/彩色更久），份数固定 1、单面；打印中可在系统队列里取消。

## Windows Office 转换桥

前置：Windows 10/11、Python 3（`python` 在 PATH）、已安装 **WPS Office** 或 **Microsoft Office**（COM 自动化）。零第三方 Python 依赖。

1. 进入 `bridge/`，双击 **`安装转换桥自启.bat`**：写入 `HKCU\...\Run` 开机自启并立即启动后台桥（隐藏窗口）；也可双击 `启动Office转换桥.bat` 前台调试。
2. 桥只监听 `127.0.0.1:18765`，日志写在 `bridge/bridge.log`（256 KB 轮转）。`python office_bridge.py --status` 可查运行/自启状态，`移除转换桥自启.bat` 卸载。
3. 在电脑浏览器打开 `http://<设备IP>/console`，点「WORD / EXCEL / PPT 转换并打印」，选原文件 → 等它转成 PDF 加入下方列表 → 核对后点「开始打印」。
4. 若修改 `convert.ps1`，**必须保存为 UTF-8 with BOM + CRLF**，否则 Windows PowerShell 5.1 会按 GBK 解析中文注释报语法错。
5. Excel 用 `Excel.Application` 优先（WPS `ket` 按 1 页宽导 PDF 会截断跨页行）；PPT 用 `kwpp`/PowerPoint（PowerPoint COM 不能隐藏窗口，需 `WithWindow=true`）。

## 关键实现参数（想自己调时看这里）

| 位置 | 常量 | 当前值 | 作用 |
|---|---|---|---|
| `firmware/main/urf_print.c` | `COLOR_BRIGHT_GAMMA` / `s_bright[]` | 1.16 | 彩色墨量提亮曲线 `t' = 255*(t/255)^gamma`（越大越亮） |
| `firmware/main/urf_print.c` | `COLOR_K_RATIO` | 70 (%) | 灰成分由黑色 K 承担的比例，其余由 CMY 补（越小越亮、K 越少） |
| `firmware/main/urf_print.c` | `AUTOFIT_SCALE` / `AUTOFIT_FILL` / `AUTOFIT_RAISE` | 120 / 96 / 260 | AirPrint URF 自动裁白边放大倍数 / 可打印区上限 / 上提行数（旧版基线；控制台 v6 已改为纸面居中，不再上提） |
| `console/index.html` | `COLOR_BRIGHT_GAMMA` / `COLOR_K_RATIO` | 1.16 / 70 | 与固件同一公式（色彩风格见 `COLOR_STYLES`：清冷 `cGain 1.06 / mGain 0.97 / yGain 0.90 / yThr 0.56`） |
| `console/index.html` | `AF_SCALE` / `AF_FILL` / `AF_RAISE` | 120 / 96 / 0 | 控制台自动放大与上限；`PAPER_ROWS=7016`、`PRINT_OFF=700`（官方 `ESC(p top=70` 使打印从纸顶 29.6 mm 起）、`DATA_H=6128`、`COVER_CROP_MAX=0.035` |
| `firmware/main/airprint_server.c` | `AIRPRINT_PORT` | 6631 | AirPrint 端口（明文 IPP，不广播 `_ipps`） |
| `bridge/convert.ps1` | Excel 页面设置 | A4 / 1 页宽 / 边距 0.25~0.3in | 覆盖工作簿原页面设置，避免 A3+61% 缩放导出的“小表格” |

更多协议细节（BJRaster3 位平面与极性、IVEC V1 会话、URF 解码、mDNS 与 iOS 的坑）见 [`docs/DESIGN.md`](docs/DESIGN.md)。

## 已知限制与安全提醒

- **仅 G2810 实测**；BJRaster3 前导里的 `ESC(p top=70` 是打印机强校验参数，改错会整页不出纸。
- **无鉴权、无 TLS**：控制台与 IPP/AirPrint 均设计在**可信家庭局域网**内使用，请勿做端口映射直接暴露公网（控制台没有登录口令，任何能访问的人都可以打印耗纸）。
- **不做外网远程打印**：不提供公网转发/云中继/异地组网方案；需要时请自行用 VPN 等成熟手段，并自担风险。
- 彩色 Wi-Fi 规格：ESP32-S3 只支持 **2.4 GHz**。
- AirPrint：份数固定 1、单面、只支持 `image/urf`（iOS/macOS 系统打印会自动栅格化）；不支持的 App 若强行发 PDF 会收到 `document-format-not-supported`。
- 打印中途取消/断网，可能已有一页进入打印机缓冲继续出纸，属于正常现象。
- 任何因使用本工程导致的打印机损坏、耗材浪费或数据问题，作者不承担责任。

## 许可与致谢

- 本项目代码（固件、控制台、转换桥、工具脚本）采用 [MIT License](LICENSE)。
- `console/pdf.min.js`、`console/pdf.worker.min.js` 为 **Mozilla pdf.js**（Apache-2.0，许可声明保留在文件头部）。
- 固件基于 **ESP-IDF v5.4.0**（Apache-2.0）与 `espressif/mdns` 组件。
- 协议逆向参考了开源社区的工作：`foozio/canon-g2010-macos`、`Vim-01/pixma-g2010-rs`、`noble6/canon-universal-driver`、Gimp-print 邮件列表等，感谢这些前人的记录。

## 声明

本项目与 Canon 公司没有任何关联，未使用或分发任何 Canon 官方固件/驱动文件；所有协议细节来自公开资料、开源社区记录及本人对自有打印机的实测抓包，仅用于让个人合法拥有的硬件实现互操作。若你所在地区对此类互操作有法律限制，请勿使用。

---

如果这个项目帮到了你，欢迎点一个 Star ⭐，也欢迎提交 Issue / PR 分享你的机型实测结果或改进。
