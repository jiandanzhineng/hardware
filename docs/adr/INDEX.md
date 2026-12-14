# ADR 索引

> 自动生成，勿手改。更新：`python E:\smart\tools\memory-index\memory_index.py --path <本层级目录>`

- 2026-11-26 [SK02 脉冲电磁锁固件规范](2026-11-26-sk02-firmware-spec.md) — SK02 脉冲电磁锁固件核心行为、按键与休眠规范
- 2026-09-17 [DAN01 加入发版编译](2026-09-17-dan01-in-release-build.md) — DAN01 加入发版编译矩阵，并发一版
- 2026-09-17 [DAN01 按 SCH V1.2 引脚](2026-09-17-dan01-pins-sch-v1-2.md) — DAN01 引脚以 ESP32-C3-DAN 原理图 SCH V1.2 为准
- 2026-09-05 [姿态子设备属性原则](2026-09-05-attitude-subdevice-attributes.md) — 姿态子设备要有 battery，不建重复属性，上层可算的不上报
- 2026-09-05 [DAN01 属性与打包约定](2026-09-05-dan01-attributes-and-packing.md) — DAN01 不报 key_count/sensor_type/pressure；矢量用 HEX 属性
- 2026-08-24 [RT01 气路、电机与属性](2026-08-24-rt01-pneumatics-and-attributes.md) — RT01 三键与气路；去掉多余属性；气压下限可改，泄压名 deflate
- 2026-08-18 [硬件模拟器（GUI）](2026-08-18-hardware-simulator.md) — 模拟器接入 CUNZHI01；压力用滑条；开局不再自动新建旧设备
