# 编译环境与常用命令

## ESP-IDF

- 使用 idf.py 前先激活：`C:\Users\46907\esp\v5.2.3\esp-idf\export.ps1`。
- 设备类型在 menuconfig → Device Selection 里选。

## 各型号独立编译（互不影响 sdkconfig）

```powershell
# RT01
idf.py -B build_rt01 -D SDKCONFIG=sdkconfig.rt01 build

# DAN01
idf.py -B build_dan01 -D SDKCONFIG=sdkconfig.dan01 -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32c3;sdkconfig.defaults.dan01" build
```

## 板测

- IDF 的 Python 已装 `bleak`；只读串口查询用 `C:\Users\46907\.espressif\python_env\idf5.2_py3.11_env\Scripts\python.exe`（已装 pyserial 3.5），115200 baud，打开前置 DTR/RTS 为 false。
- RT01 裸板脚本 `docs/temp/rt01_board_test.py`，默认 COM17。
- DAN01 脚本 `python docs/temp/dan01_board_test.py --port COM16`；开发板是 `USB-SERIAL CH340K`。
- DAN01 按 SCH V1.2 改引脚后（2026-09-17）COM16 板测通过：身份 `f85b1b4d9564`，AS201 有数据，电池约 94%。

## 发版

- 发版步骤见 `docs/agent/发版.md`；v1.1.41 起 GitHub Actions 矩阵含 DAN01。

## 固件架构与产物

- `E:\smart\hard\gujian` 和 `E:\smart\hard\yuancheng` 只存固件**编译产物**（.bin）和烧录/下载工具，不含源码；源码在上游 GitHub `jiandanzhineng/hardware`（项目名 `under_silicon`）。
- MCU ESP32-C3（RISC-V + BLE5.0 + WiFi），ESP-IDF v5.2.3，`main` 基于乐鑫 BLUFI 示例改造（`blufi_example_main.c`）；BLE BLUFI 传 WiFi 凭证；联网后走 MQTT client，默认 broker `mqtt://easysmart.local`，订阅 `/all`，支持局域网网关自动发现 broker。
- OTA：`esp_https_ota`；`gujian/download_github_release.py` 拉 GitHub release 最新 bin。
- 同一份代码通过条件编译产出 8 个型号固件：QIYA、DIANJI、DZC01、PJ01、QTZ、TD01、CUNZHI01、ZIDONGSUO，专属逻辑在 `components/base_device/*.c`。
- `E:\smart\microPython` 下的 bin 是官方 MicroPython for ESP32-C3 固件，与自研 IDF 固件是两条路线（用途可能是原型验证）。
- 发布：`https://firmware.undersilicon.cn`，清单 `/firmware/latest/version.json`（取时加随机 query 防缓存）；流程见 `固件发布位置说明.md`、`agent/发版.md`。
