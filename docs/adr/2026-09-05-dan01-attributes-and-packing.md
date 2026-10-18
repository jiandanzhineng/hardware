---
date: 2026-09-05
summary: DAN01 不报 key_count/sensor_type/pressure；矢量用 HEX 属性
supersedes: ADR-DAN01去掉keycount与sensortype.md, ADR-DAN01去掉pressure留height.md, ADR-DAN01矢量HEX打包.md, ADR-DAN01磁场校准action.md
---

# DAN01 属性与打包约定

1. 删除 `key_count`、`sensor_type`、`pressure`，保留 `height`。
2. `quat`、`accel`、`gyro`、`mag` 各用一个只读 HEX 字符串，不上 `roll`/`pitch`/`yaw`。
3. HEX 无 `0x`，与 AS201 数据段相同的小端 int16 原字节。
4. 下行 action 增加 `mag_cal_start`（开始磁场校准）和 `mag_cal_end`（结束）。
