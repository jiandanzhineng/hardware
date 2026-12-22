# 开发笔记

固件与设备定义的事实备忘。用户要求见 [adr/INDEX.md](adr/INDEX.md)，环境指定见 [user-config.md](user-config.md)。

## 编译环境与命令

- ESP-IDF 路径、RT01/DAN01 独立编译命令、板测脚本与串口号见 [note/environment.md](note/environment.md)。
- 发版步骤见 [agent/发版.md](agent/发版.md)。

## 电池

- DAN01 与 ZIDONGSUO 电池硬件一致；两种采样实现的参数、DAN01 约 9.2 V 异常的分析见 [note/battery.md](note/battery.md)。

## DAN01 硬件与属性

- SCH V1.2 引脚：AS201 TX GPIO18 / RX GPIO19 / RST GPIO4；KEY GPIO5；BAT_ADC GPIO0、BAT_EN GPIO1；LED GPIO10；须 `CONFIG_ESP_CONSOLE_SECONDARY_NONE`。详见 [adr/2026-09-17-dan01-pins-sch-v1-2.md](adr/2026-09-17-dan01-pins-sch-v1-2.md)。
- 属性只报 `height`（不报 `pressure`/`key_count`/`sensor_type`）；`quat`/`accel`/`gyro`/`mag` 各一个 HEX 属性。
- 原理图、PCB、供电设计注意事项在 `E:\smart\project\pcb`（见其 `docs/note/dan01-board.md`）。
- 设备定义：[设备定义/DAN01设备定义.md](设备定义/DAN01设备定义.md)。
- AS201 说明书 V1.1 在 `reference/HLK-AS201/`（官方资料页 https://h.hlktech.com/Mobile/download/FDetail/365.html ）。模块自带 BLE 5.1（名称 AS201-XXXX），协议里没有关蓝牙/休眠命令；平均 9 mA。常用命令：0x10 版本、0x16 回传速率、0x1A 上报开关、0x1D/0x1E 磁场校准、0x1F 订阅；PDF 有密码，用 pdftoppm 转图查看（pdftotext 表格会错位）。

## 文档索引

- 设备定义、Device API、MQTT 消息格式、OTA 方案、新增设备类型指南的入口在 [index.md](index.md)。

## 固件架构

- 源码上游、MCU/IDF 版本、BLUFI 配网、MQTT、OTA、8 个型号、发布地址见 [note/environment.md](note/environment.md) 的「固件架构与产物」。
