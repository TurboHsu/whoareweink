# 🙋 WhoareweInk

> 🌐 **在线控制网页（WebBluetooth / PWA）**：**[https://whoareweink.0v0.rs/](https://whoareweink.0v0.rs/)**
>
> 🧩 **3D 打印外壳**：**[TurboHsu/3DModels](https://github.com/TurboHsu/3DModels)**（[桌面底座版 `huawei_eink`](https://github.com/TurboHsu/3DModels/tree/master/huawei_eink) / [磁吸顶针版 `huawei_eink_pogo`](https://github.com/TurboHsu/3DModels/tree/master/huawei_eink_pogo)）
>
> 基于 **[mccding/huaweimoink](https://github.com/mccding/huaweimoink)**（原项目源自 [atunverse/moink](https://github.com/atunverse/moink)）深度改造的 **ESP32-C3 + WebBluetooth** 四色电子墨水屏（768×552 黑/白/黄/红）电子拍立得 / 桌面相框 / 待办挂件。

---

## ✨ 相对原版 MoInk 的主要改动

| 模块 | 原版 MoInk | WhoareweInk（本仓库） |
|------|-----------|----------------------|
| **通信方式** | SoftAP 热点 + 内嵌 HTTP 服务器（连热点会中断手机/电脑上网） | **纯 BLE (NimBLE) + WebBluetooth**：彻底移除 WiFi / SoftAP / Captive Portal / HTTP 服务与固件内嵌网页；网页可静态托管在任意 HTTPS 站点或 `localhost`，手机和电脑无需断网随时直连控制 |
| **固件体积** | ~1.13 MB（含内嵌网页与 WiFi 协议栈，Flash 占用 ~86%） | **~608 KB**（Flash 占用 **47.5%**，移除 `index_html.h`，启动后空闲堆 **~73 KB**） |
| **电源管理** | 空闲定时深睡 + 外置 GPIO5 按键唤醒 | **Auto Light Sleep + BLE Modem Sleep 智能休眠**：无需外置唤醒按键！无蓝牙连接空闲 60 秒后自动切换为 500ms 慢速广播并释放 PM 锁，硬件自动在广播间隙进入 Light Sleep；收到 WebBluetooth 连接请求毫秒级唤醒，断开后保持 60 秒高速广播宽限期（插线连接 PC 串口调试时 USB-Serial-JTAG 自动保持唤醒，脱离 USB 供电后自动轻睡） |
| **网页编辑器** | 单图 Cropper 裁剪 | **PPT 式多图自由排版画布编辑器**：固定比例画布支持同时添加 N 张图片、自由拖动（中心自动吸附对齐）、双指捏合/手柄缩放、自由旋转、图层上下调整、画布四色底色（白/黑/黄/红），方图默认居中留白 |
| **界面与体验** | 基础表单界面，仅中文 | **暖纸墨韵（Paper & Ink）移动优先设计**：吸顶磨砂顶栏、实体墨水屏相框预览、手机端底部固定上传栏、**跟随系统深色/浅色模式**、**跟随系统 Locale 中/英双语**、**BLE 蓝牙设备管理抽屉**（历史设备记忆、一键重连、自动静默回连、电量/内存实时状态、在线改名） |
| **核心功能保留** | `eink-warm` 暖调四色抖动、文字叠加、待办清单、8 槽相册轮播、4 套竖版自动日历、OTA 双分区 | **100% 保留**，并支持通过 BLE 进行 106 KB 帧传输（~17–20 KB/s，CRC16 校验）、轮播缩略图反向流式下载（~50 KB/s）与 BLE 固件 OTA 升级（ESP32-C3 `chip_id = 0x0005`，兼容 S3 `0x0009`） |

---

## 🔌 硬件接线（Pinout · ESP32-C3）

引脚定义与 [src/epd_drv.h](src/epd_drv.h) 一致，默认屏幕模式为 **A1**（768×552 四色墨水屏，输出默认旋转 180°）：

| 信号 | ESP32-C3 GPIO | 用途 |
|------|:---:|------|
| `3.3V` | `3V3` | 墨水屏供电（接开发板 3V3） |
| `GND` | `GND` | 墨水屏地（接开发板 GND） |
| `SCK` | `4` | 墨水屏 SPI 时钟 |
| `MOSI` | `6` | 墨水屏 SPI 数据 |
| `CS` | `7` | 墨水屏片选 |
| `DC` | `1` | 数据 / 命令选择 |
| `RST` | `3` | 墨水屏复位 |
| `BUSY` | `10` | 墨水屏忙信号 |
| 电池 ADC | `0` | `ADC1_CH0`（470k:100k 分压，可选） |
| 唤醒键 | `5` | 已禁用（本版采用 Auto Light Sleep + BLE 自动唤醒，无需外置按键） |
| 通信指示灯 | `8` | ESP32-C3 SuperMini 板载蓝灯（低电平有效），BLE TX/RX 通信时闪烁 |

配套 **3D 打印外壳**（参数化 3D 模型源码）：[TurboHsu/3DModels](https://github.com/TurboHsu/3DModels)（[桌面底座版 `huawei_eink`](https://github.com/TurboHsu/3DModels/tree/master/huawei_eink) · [磁吸顶针版 `huawei_eink_pogo`](https://github.com/TurboHsu/3DModels/tree/master/huawei_eink_pogo)）

---

## 📡 BLE GATT 协议简介

- **Service UUID**：`4d6f496e-6b00-4000-8000-000000000001`
- **CTRL Characteristic**（`...0002`，`WRITE` + `NOTIFY`）：请求头、小包 RPC（`/api/info`、`/api/settings`、`/api/todo`、`/api/time`、`/api/calendar/*`、`/api/carousel/*`）与 4 KB 窗口流控 ACK
- **DATA Characteristic**（`...0003`，`WRITE_NO_RSP` + `WRITE` + `NOTIFY`）：大文件流式传输（帧上传 `/api/frame`、轮播加图 `/api/carousel/add`、缩略图下载 `/api/carousel/frame`、BLE OTA `/api/upload`），自适应协商 MTU（实测最高 517，Web 端采用 240B 跨平台安全分片 + 4 KB ACK 流控）

---

## 🚀 快速开始

### 1. 编译与烧录固件（ESP32-C3）

```bash
# 编译固件（PlatformIO + ESP-IDF 6.1）
pio run -e moink

# 烧录到 ESP32-C3（按实际串口号修改）
pio run -e moink -t upload --upload-port COM6
```

### 2. 打开控制网页（WebBluetooth / PWA）

直接访问已部署的在线页面（支持安装为手机/桌面 PWA，离线可用）：

- **在线地址**：[https://whoareweink.0v0.rs/](https://whoareweink.0v0.rs/)

如需本地运行或自行托管，网页位于 [page/](page/) 目录（含 `index.html`、`manifest.webmanifest`、`sw.js`、`icon.svg`），**无需嵌入固件**：

```bash
cd page
python -m http.server 8080
```

在支持 WebBluetooth 的浏览器（桌面 Chrome / Edge、Android Chrome、iOS Bluefy）打开 `http://localhost:8080` 或你的 HTTPS 站点，点击右上角蓝牙胶囊选择 `MoInk-XXXX` 即可连接使用。

---

## 🙏 致谢与许可

- 原项目：[mccding/huaweimoink](https://github.com/mccding/huaweimoink) 与 [atunverse/moink](https://github.com/atunverse/moink)（`eink-warm` 暖调算法与四色屏驱动底座）
- 本仓库改版作者：**TurboHsu**
- 开源协议沿用 [GPL-3.0](LICENSE)
