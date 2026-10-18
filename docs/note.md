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
- 设备定义：[设备定义/DAN01设备定义.md](设备定义/DAN01设备定义.md)。

## 文档索引

- 设备定义、Device API、MQTT 消息格式、OTA 方案、新增设备类型指南的入口在 [index.md](index.md)。

## 固件架构

- 源码上游、MCU/IDF 版本、BLUFI 配网、MQTT、OTA、8 个型号、发布地址见 [note/environment.md](note/environment.md) 的「固件架构与产物」。
