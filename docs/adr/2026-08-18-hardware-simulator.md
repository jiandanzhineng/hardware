---
date: 2026-08-18
summary: 模拟器接入 CUNZHI01；压力用滑条；开局不再自动新建旧设备
supersedes: ADR-gui模拟器CUNZHI01与自动新建.md, ADR-gui模拟器game变量折叠.md
---

# 硬件模拟器（GUI）

1. 模拟器增加 CUNZHI01，参考硬件代码和现有虚拟设备。
2. 踮脚压力、阔约压力做成左右滑条，min 0、max 200，方便修改。
3. 开局不再自动新建 TD01、QTZ、QIYA、PJ01；其他自动新建保留；新增 CUNZHI01 自动新建。
4. 所有 `game` 开头的变量默认折叠，需要时再展开。
