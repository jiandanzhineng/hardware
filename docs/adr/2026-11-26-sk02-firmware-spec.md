---
date: 2026-11-26
summary: SK02 脉冲电磁锁固件核心行为、按键与休眠规范
---

# SK02 脉冲电磁锁固件规范

- **设备类型**：`SK02` 并入 `hardware` 仓库（保留独立测试固件 `project/SK02`）。
- **锁定与解锁**：`open`（`1`=未锁定默认，`0`=锁定）；写 `open=1` 或 `action: "unlock"` 均发 500ms 脉冲，冷却 3s（硬件 GPTimer IRAM-safe 关断）。
- **按键拆分**：K3 (`GPIO8`) 对应 `button0`/`key0_clicked`，K4 (`GPIO10`) 对应 `button1`/`key1_clicked`；未锁定发脉冲，锁定拦截脉冲但照常上报按键。
- **锁定倒计时**：新增 `lock_ttl`（`0~86400s`），`open=0` 默认启动 600s 倒计时，主控端可写 `lock_ttl` 或重发 `open=0` 刷新；设备每 5s 检查，到期仅切 `open=1`（不发脉冲、不断网）。
- **安全与供电**：无紧急模式；锁定禁止长按 K5 关机；`sleep_time` 到期关 Wi-Fi 并切未锁定离线模式（不进 deep sleep）。
- **灯与电量**：`GPIO4` 遵循 `hardware` 逻辑且待机呼吸；`battery` 占位 `0`。
