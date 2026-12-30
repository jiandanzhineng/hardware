# 设备API参考文档

本文档描述了项目中所有虚拟设备的API接口、属性定义和使用方法。

## 目录

- [通用设备属性](#通用设备属性)
- [TD01 双路电机控制器](#td01-双路电机控制器)
- [DIANJI 电击设备](#dianji-电击设备)
- [ZIDONGSUO 自动锁](#zidongsuo-自动锁)
- [QTZ 激光测距传感器](#qtz-激光测距传感器)
- [PJ01 PWM电机控制器](#pj01-pwm电机控制器)
- [QIYA 气压检测设备](#qiya-气压检测设备)
- [DZC01 电子秤](#dzc01-电子秤)
- [CUNZHI01 寸止01设备](#cunzhi01-寸止01设备)
- [RT01 乳头按摩](#rt01-乳头按摩)
- [MQTT通信协议](#mqtt通信协议)
- [错误代码](#错误代码)

## 通用设备属性

所有设备都继承以下基础属性：

### 基础属性

| 属性名          | 类型   | 读写权限 | 描述             | 默认值       | 范围    |
| --------------- | ------ | -------- | ---------------- | ------------ | ------- |
| `device_type` | string | 只读     | 设备类型标识     | 根据设备而定 | -       |
| `sleep_time`  | int    | 读写     | 设备休眠时间(秒) | 7200         | 0-86400 |
| `battery`     | int    | 只读     | 电池电量百分比   | 80-100       | 0-100   |

### 通用动作

- **心跳上报**: 设备每10秒自动上报所有可读属性
- **电池监控**: 设备自动监控电池电量变化
- **休眠管理**: 当超过 `sleep_time`秒无消息时，设备进入深度休眠
- **指示灯闪烁**: 收到 `{"method":"action","action":"blink"}` 时，支持 connected LED 的设备会快速闪烁3秒

---

## TD01 单路电机控制器

**设备类型**: `TD01`
**描述**: 单路可调电机智能插座，支持PWM电机控制

### 设备属性

| 属性名    | 类型 | 读写权限 | 描述     | 默认值 | 范围  |
| --------- | ---- | -------- | -------- | ------ | ----- |
| `power` | int  | 读写     | 功率控制 | 0      | 0-255 |

### 功能说明

- **功率控制**: 通过PWM信号控制输出的功率
- **按键检测**: 内置按键，按下时触发 `key_boot_clicked`动作
- **实时响应**: 属性变化立即生效，无延迟

### 硬件接口

- **GPIO 7**: 功率输出 (DIMMABLE_GPIO_1)
- **GPIO 9**: 按键输入
- **GPIO 2/3**: 开关控制输出

### 使用示例

```json
// 设置功率为50%
{
  "method": "set",
  "key": "power",
  "value": 128,
  "msg_id": 1001
}

// 设置功率为最大值
{
  "method": "update",
  "power": 255,
  "msg_id": 1002
}
```

### 触发事件

- **按键事件**: 当按下设备按键时，发送 `key_boot_clicked`动作消息

---

## DIANJI 电击设备

**设备类型**: `DIANJI`
**描述**: 电击设备，支持电压控制和定时电击功能

### 设备属性

| 属性名      | 类型 | 读写权限 | 描述             | 默认值 | 范围    |
| ----------- | ---- | -------- | ---------------- | ------ | ------- |
| `voltage` | int  | 读写     | 输出电压值       | 0      | 0-100   |
| `delay`   | int  | 读写     | 电击间隔时间(ms) | 30     | 20-1000 |
| `shock`   | int  | 读写     | 电击开关状态     | 0      | 0-1     |

### 功能说明

- **电压控制**: 通过PWM升压电路控制输出电压
- **定时电击**: 支持设定时间间隔的电击功能
- **安全保护**: 内置电压监控和过压保护
- **PID控制**: 使用PID算法精确控制输出电压

### 硬件接口

- **GPIO 3**: 输出控制1 (O1)
- **GPIO 19**: 输出控制2 (O2)
- **GPIO 10**: PWM升压控制 (BOOST_PWM)
- **GPIO 4**: 升压电压检测 (BOOST_ADC)
- **GPIO 12/13**: LED指示灯

### 特殊动作

```json
// 执行定时电击
{
  "method": "dian",
  "time": 5000,
  "voltage": 50
}
```

### 使用示例

```json
// 设置电压为50V
{
  "method": "set",
  "key": "voltage",
  "value": 50,
  "msg_id": 2001
}

// 开启电击
{
  "method": "set",
  "key": "shock",
  "value": 1,
  "msg_id": 2002
}
```

### 安全注意事项

⚠️ **警告**: 此设备涉及高压电路，使用时请确保安全措施到位 因使用不当可能导致设备损坏或人身伤害需自行负责

---

## ZIDONGSUO 自动锁

**设备类型**: `ZIDONGSUO`
**描述**: 智能自动锁，支持舵机控制和状态指示

### 设备属性

| 属性名   | 类型 | 读写权限 | 描述       | 默认值 | 范围 |
| -------- | ---- | -------- | ---------- | ------ | ---- |
| `open` | int  | 读写     | 锁开关状态 | 0      | 0-1  |

### 功能说明

- **舵机控制**: 通过舵机实现锁的开关动作
- **状态指示**: LED灯显示当前锁状态
- **按键控制**: 支持物理按键操作
- **电池监控**: 实时监控电池电压和电量

### 硬件接口

- **GPIO 6**: 按键输入 (BUTTON_PIN)
- **GPIO 7**: 舵机控制 (SERVO_PIN)
- **GPIO 10**: LED状态指示 (LED_PIN)
- **GPIO 1**: 电池检测使能 (BAT_EN_GPIO)
- **ADC Channel 0**: 电池电压检测

### 状态映射

- `open = 0`: 锁关闭状态，舵机角度180°，LED亮
- `open = 1`: 锁开启状态，舵机角度0°，LED灭

### 使用示例

```json
// 开锁
{
  "method": "set",
  "key": "open",
  "value": 1,
  "msg_id": 3001
}

// 关锁
{
  "method": "set",
  "key": "open",
  "value": 0,
  "msg_id": 3002
}
```

### 触发事件

- **按键事件**: 当按下设备按键时，发送 `key_clicked`动作消息

**示例**:

```json
{
  "method": "action",
  "action": "key_clicked"
}
```

---

## QTZ 激光测距传感器

**设备类型**: `QTZ`
**描述**: 基于VL6180X的高精度激光测距传感器，支持距离检测和阈值报警

### 设备属性

| 属性名              | 类型  | 读写权限 | 描述             | 默认值 | 范围      |
| ------------------- | ----- | -------- | ---------------- | ------ | --------- |
| `distance`        | float | 只读     | 当前检测距离(mm) | 0      | 10-500    |
| `report_delay_ms` | int   | 读写     | 上报间隔时间(ms) | 10000  | 100-10000 |
| `low_band`        | int   | 读写     | 低阈值(mm)       | 60     | 0-200     |
| `high_band`       | int   | 读写     | 高阈值(mm)       | 150    | 0-200     |
| `button0`         | int   | 只读     | 按键0状态        | 0      | 0-1       |
| `button1`         | int   | 只读     | 按键1状态        | 0      | 0-1       |

### 功能说明

- **精确测距**: 使用VL6180X传感器，测量精度±1mm
- **阈值监控**: 支持设置高低阈值，超出范围时自动报警
- **双按键**: 两个独立按键，支持状态检测
- **数据持久化**: 阈值设置保存到NVS存储

### 硬件接口

- **GPIO 4**: I2C SDA (I2C_MASTER_SDA_IO)
- **GPIO 5**: I2C SCL (I2C_MASTER_SCL_IO)
- **GPIO 2**: 按键0输入 (BUTTON0_GPIO)
- **GPIO 3**: 按键1输入 (BUTTON1_GPIO)

### 传感器规格

- **测量范围**: 0-500mm
- **精度**: ±1mm
- **接口**: I2C (地址: 0x29)
- **更新频率**: 可配置 (默认1秒)

### 使用示例

```json
// 设置低阈值
{
  "method": "set",
  "key": "low_band",
  "value": 80,
  "msg_id": 4001
}

// 设置高阈值
{
  "method": "set",
  "key": "high_band",
  "value": 120,
  "msg_id": 4002
}

// 查询当前距离
{
  "method": "get",
  "key": "distance",
  "msg_id": 4003
}
```

### 触发事件

- **低阈值触发**: 当距离小于 `low_band`时，发送 `low`动作消息
- **高阈值触发**: 当距离大于 `high_band`时，发送 `high`动作消息
- **按键事件**: 按键按下/释放时发送相应动作消息

**触发事件示例**:

```json
// 距离低于阈值时的触发消息
{
  "method": "low"
}

// 距离高于阈值时的触发消息
{
  "method": "high"
}

// 按键0按下时的消息
{
  "method": "update",
  "msg_id": 0,
  "key": "button0",
  "value": 1
}

// 按键0释放时的消息
{
  "method": "update",
  "msg_id": 0,
  "key": "button0",
  "value": 0
}
```

---

## PJ01 PWM电机控制器

**设备类型**: `PJ01`
**描述**: PWM电机控制器，使用 `power`(0-255)控制输出功率，无电池设计

### 设备属性

| 属性名    | 类型 | 读写权限 | 描述     | 默认值 | 范围  |
| --------- | ---- | -------- | -------- | ------ | ----- |
| `power` | int  | 读写     | 功率控制 | 0      | 0-255 |

### 功能说明

- **PWM控制**: 通过 `power`(0-255)控制输出，占空比 `duty = 1023 - power * 4`
- **GPIO控制**: 内置转向控制引脚(TURN_PIN)和LED指示引脚(LED_PIN)
- **无电池设计**: 该设备不包含电池属性，适用于外部供电场景
- **实时响应**: 属性变化立即生效

### 设备动作

* 暂无

### 使用示例

#### 设置功率

```javascript
// 设置功率为50% (128/255)
controller.setDeviceProperty('pj01001aabbcc', 'power', 128);

// 设置最大功率
controller.setDeviceProperty('pj01001aabbcc', 'power', 255);

// 停止电机
controller.setDeviceProperty('pj01001aabbcc', 'power', 0);
```

#### 电机控制动作

#### 读取当前功率

```javascript
// 获取当前功率
controller.getDeviceProperty('pj01001aabbcc', 'power');
```

### 注意事项

1. **电机保护**: 建议在长时间高速运行后适当降低速度，避免电机过热
2. **无电池监控**: PJ01设备不包含电池属性，无需关注电池电量

---

## QIYA 气压检测设备

**设备类型**: `QIYA`
**描述**: 气压检测设备，支持气压和温度测量

### 设备属性

| 属性名              | 类型  | 读写权限 | 描述             | 默认值 | 范围    |
| ------------------- | ----- | -------- | ---------------- | ------ | ------- |
| `pressure`        | float | 只读     | 气压值(kPa)      | 0      | -40-40  |
| `temperature`     | float | 只读     | 环境温度(°C)    | 25.0   | -40-85  |
| `report_delay_ms` | int   | 读写     | 数据上报间隔(ms) | 5000   | 0-60000 |

---

## DZC01 电子秤

**设备类型**: `DZC01`
**描述**: 智能电子秤，支持重量采集、OLED显示及去皮/校准功能。主要通过API进行重量采集，可以调整 `report_delay_ms`调节自动上报时间

### 设备属性

| 属性名               | 类型   | 读写权限 | 描述                 | 默认值 | 范围     |
| -------------------- | ------ | -------- | -------------------- | ------ | -------- |
| `weight`           | int    | 只读     | 当前重量(g)          | 0      | 0-5000   |
| `report_delay_ms`  | int    | 读写     | 重量上报间隔时间(ms) | 5000   | 100-5000 |
| `display_mode`     | int    | 读写     | 显示模式             | 1      | 1-2      |
| `display_on`       | int    | 读写     | 屏幕开关             | 1      | 0-1      |
| `display_contrast` | int    | 读写     | 屏幕对比度           | 255    | 0-255    |
| `line1_text`       | string | 读写     | 自定义文本行1        | ""     | -        |
| `line2_text`       | string | 读写     | 自定义文本行2        | ""     | -        |
| `button2`          | int    | 只读     | 按键2状态            | 0      | 0-1      |

### 功能说明

- **重量采集**: 使用HX711传感器采集重量，支持去皮和校准
- **OLED显示**:
  - 模式1: 显示当前重量和网络状态
  - 模式2: 显示自定义文本(`line1_text`, `line2_text`)
- **按键功能**:
  - KEY1: 休眠/唤醒
  - KEY2: 自定义功能(更新 `button2`属性)
  - KEY3: 去皮(归零)
  - KEY4: 500g校准
- **数据存储**: 校准参数自动保存至NVS

### 硬件接口

- **GPIO 0**: HX711 SCK
- **GPIO 1**: HX711 DT
- **GPIO 6**: OLED SCL
- **GPIO 7**: OLED SDA
- **GPIO 5**: KEY1 (电源)
- **GPIO 2**: KEY2 (自定义)
- **GPIO 19**: KEY3 (去皮)
- **GPIO 18**: KEY4 (校准)

### 使用示例

```json
// 设置显示模式为自定义文本
{
  "method": "update",
  "display_mode": 2,
  "line1_text": "Hello",
  "line2_text": "World",
  "msg_id": 5001
}

// 关闭屏幕
{
  "method": "set",
  "key": "display_on",
  "value": 0,
  "msg_id": 5002
}
```

---

## CUNZHI01 寸止01设备

**设备类型**: `CUNZHI01`
**描述**: 集成跳蛋电机、双通道压力监测及高压电脉冲刺激的多功能设备

### 设备属性

| 属性名            | 类型  | 读写权限 | 描述               | 默认值 | 范围      |
| ----------------- | ----- | -------- | ------------------ | ------ | --------- |
| `power`           | int   | 读写     | 电机震动强度       | 0      | 0-255     |
| `voltage`         | int   | 读写     | 电脉冲强度         | 0      | 0-100     |
| `pressure`        | int   | 只读     | 压力通道1数值(欧姆)| 0      | 0-99999   |
| `pressure1`       | int   | 只读     | 压力通道2数值(欧姆)| 0      | 0-99999   |
| `report_delay_ms` | int   | 读写     | 状态上报周期(ms)   | 1000   | 100-10000 |

### 功能说明

- **电机控制**: 通过PWM控制震动强度 (`power`)
- **电脉冲刺激**: 通过升压电路和H桥输出双向电脉冲，强度可调 (`voltage`)
- **压力监测**: 双通道压力传感器实时监测挤压状态
- **电池管理**: 自动监测电池电压

### 硬件接口

- **GPIO 7**: 电机控制 (PWM) / LED指示灯
- **GPIO 6**: 电脉冲升压控制 (PWM)
- **GPIO 4/5**: 电脉冲方向控制
- **GPIO 2/3**: 压力传感器ADC输入
- **GPIO 0/1**: 电池电压检测

### 使用示例

```json
// 设置震动和电击
{
  "method": "update",
  "power": 150,
  "voltage": 30,
  "msg_id": 6001
}
```

---

## RT01 乳头按摩

**设备类型**: `RT01`
**描述**: 负压吸附 + 电机揉搓。气泵吸气、电磁阀泄压、I2C 气压闭环、电机正反转/正弦转。

### 设备属性

| 属性名 | 类型 | 读写权限 | 描述 | 默认值 | 范围 |
| --- | --- | --- | --- | --- | --- |
| `pressure` | float | 只读 | 当前气压(kPa) | 0 | -40–40 |
| `target_pressure` | float | 读写 | 目标气压，高于此值才吸 | 0 | >= `min_pressure` |
| `min_pressure` | float | 读写 | 气压下限，触达则关泵 | -40 | -40–0 |
| `deflate` | int | 读写 | 泄压 | 0 | 0=保压, 1=泄压 |
| `motor` | int | 读写 | 电机强度 | 0 | -100–100，0=停 |

无 `pump`、`motor_mode`、`report_delay_ms`。不上报温度。只走通用心跳 `report`。

### 功能说明

- 气路：泵开=吸，`deflate=1`=泄压，都关=保持。泄压时强制关泵。
- 闭环：`pressure` > `target_pressure` 才吸；低于目标不操作。远程停吸把 `target_pressure` 改回 0。
- KEY1 按住一直吸，KEY2 按住泄压，KEY3 点按切换 停→正转→反转→正弦(约10s)→停。
- 正弦是本地状态；写 `motor` 会退出正弦。

### 使用示例

```json
{"method":"set","key":"target_pressure","value":-15,"msg_id":4001}
{"method":"set","key":"motor","value":60,"msg_id":4002}
{"method":"set","key":"deflate","value":1,"msg_id":4003}
```

---

## DAN01 十轴姿态传感器

**设备类型**: `DAN01`
**描述**: ESP32-C3 通过 UART 读取 HLK-AS201，加速度、角速度、磁场和四元数以原始小端 HEX 上报。

### 设备属性

| 属性名 | 类型 | 读写权限 | 描述 | 默认值 | 范围/单位 |
| --- | --- | --- | --- | --- | --- |
| `report_delay_ms` | int | 读写 | 周期更新间隔 | 200 | 50-10000 ms |
| `accel` | string | 只读 | 加速度 XYZ 原始值 | `""` | 12 位 HEX，3xint16 |
| `gyro` | string | 只读 | 角速度 XYZ 原始值 | `""` | 12 位 HEX，3xint16 |
| `mag` | string | 只读 | 磁场 XYZ 原始值 | `""` | 12 位 HEX，3xint16 |
| `quat` | string | 只读 | 四元数 Q0-Q3 原始值 | `""` | 16 位 HEX，4xint16 |
| `temperature` | float | 只读 | 板上温度 | 0 | degC |
| `height` | float | 只读 | 气压换算高度 | 0 | m |
| `button0` | int | 只读 | 板载按键 | 0 | 0=松开，1=按下 |
| `mag_accuracy` | int | 只读 | 磁力计精度 | 0 | 0-3 |

HEX 字节顺序与 AS201 数据段一致。上层按小端 `int16` 解码后，`accel`、`gyro`、`mag`、`quat` 分别乘 `0.00478515625`、`0.0625`、`0.006103515625`、`0.000030517578125`。

### 设备动作

```json
{"method":"action","action":"mag_cal_start"}
{"method":"action","action":"mag_cal_end"}
```

按键下降沿上报 `{"method":"action","action":"key_clicked"}`。

---

## HX01 呼吸监测模块

**设备类型**: `HX01`
**描述**: 基于 ESP32-C3 与驻极体咪头放大电路的板端实时呼吸监测模块，支持二态呼吸检测（静息 / 呼吸中）、气流强度上报、底噪校准与按键事件。

### 设备属性

| 属性名 | 类型 | 读写权限 | 描述 | 默认值 | 范围/单位 |
| --- | --- | --- | --- | --- | --- |
| `report_delay_ms` | int | 读写 | 周期更新间隔 | 200 | 50-10000 ms |
| `breath_state` | int | 只读 | 当前呼吸状态 | 0 | 0=静息，1=呼吸中（不再输出 2） |
| `breath_intensity` | int | 只读 | 当前呼吸气流强度 | 0 | 0-100 |
| `sensitivity` | int | 读写 | 呼吸识别灵敏度（存 NVS） | 50 | 0-100 |
| `breath_action_en` | int | 读写 | 呼吸切换 `action` 事件开关（存 NVS） | 0 | 0=关闭，1=开启 |
| `button0` | int | 只读 | 板载按键 SW2 状态 | 0 | 0=松开，1=按下 |

状态变化时立即推送 `update` 并同步 BLE GATT；连续静默（`breath_state=0` 且 `breath_intensity=0`）超过 3 秒后暂停周期 `update` 节能，检测到呼吸立即恢复。

### 设备动作

```json
{"method":"action","action":"calibrate_noise"}
```

按键下降沿上报 `{"method":"action","action":"key_clicked"}`；当 `breath_action_en=1` 时，呼吸状态切换额外上报 `breath_start` / `breath_stop`（旧版固件的 `breath_state=2` 与 `exhale_start` / `inhale_start` 已合并废弃，客户端如需兼容旧固件可继续将 `2` 视同 `1`）。

---

## MQTT通信协议

### 主题格式

- **设备上报**: `/dpub/{mac_address}` (设备发布消息到此主题)
- **设备命令**: `/drecv/{mac_address}` (设备订阅此主题接收命令)
- **全局广播**: `/all` (所有设备都会订阅此主题)

其中 `{mac_address}` 是设备的MAC地址，格式为12位十六进制字符串（如：`aabbccddeeff`）

### 消息格式

#### 1. 设备上报 (Report)

```json
{
  "method": "report",
  "device_type": "TD01",
  "power1": 128,
  "power2": 200,
  "battery": 85,
  "sleep_time": 7200
}
```

#### 2. 设置属性 (Set)

```json
{
  "method": "set",
  "key": "power1",
  "value": 255,
  "msg_id": 1001
}
```

#### 3. 获取属性 (Get)

```json
{
  "method": "get",
  "key": "battery",
  "msg_id": 1002
}
```

#### 4. 批量更新 (Update)

```json
{
  "method": "update",
  "power1": 255,
  "power2": 0,
  "sleep_time": 3600,
  "msg_id": 1003
}
```

#### 5. 属性响应 (Response)

```json
{
  "method": "update",
  "msg_id": 1002,
  "key": "battery",
  "value": 85
}
```

#### 6. 动作消息 (Action)

```json
{
  "method": "action",
  "action": "key_boot_clicked"
}
```

### QoS级别

- **设备上报**: QoS 1 (至少一次)
- **命令下发**: QoS 1 (至少一次)
- **响应消息**: QoS 1 (至少一次)

---

## 错误代码

| 错误代码 | 描述         | 解决方案                   |
| -------- | ------------ | -------------------------- |
| -1       | 属性不存在   | 检查属性名称是否正确       |
| -2       | 属性只读     | 使用只读属性不能设置值     |
| -3       | 值超出范围   | 检查设置值是否在允许范围内 |
| -4       | JSON格式错误 | 检查消息格式是否正确       |
| -5       | 设备离线     | 检查设备连接状态           |

---

## 编程示例

### Python示例 (使用paho-mqtt)

```python
import paho.mqtt.client as mqtt
import json
import time

class DeviceController:
    def __init__(self, broker_host="localhost", broker_port=1883):
        self.client = mqtt.Client()
        self.client.on_connect = self._on_connect
        self.client.on_message = self._on_message
        self.client.connect(broker_host, broker_port, 60)
        self.client.loop_start()
  
    def _on_connect(self, client, userdata, flags, rc):
        print(f"Connected with result code {rc}")
        # 订阅所有设备上报和全局广播
        client.subscribe("/dpub/+")
        client.subscribe("/all")
  
    def _on_message(self, client, userdata, msg):
        topic = msg.topic
        payload = json.loads(msg.payload.decode())
        print(f"Received from {topic}: {payload}")
  
    def set_device_property(self, mac_address, key, value, msg_id=None):
        """设置设备属性"""
        if msg_id is None:
            msg_id = int(time.time() * 1000)
  
        command = {
            "method": "set",
            "key": key,
            "value": value,
            "msg_id": msg_id
        }
  
        topic = f"/drecv/{mac_address}"
        self.client.publish(topic, json.dumps(command), qos=1)
  
    def get_device_property(self, mac_address, key, msg_id=None):
        """获取设备属性"""
        if msg_id is None:
            msg_id = int(time.time() * 1000)
  
        command = {
            "method": "get",
            "key": key,
            "msg_id": msg_id
        }
  
        topic = f"/drecv/{mac_address}"
        self.client.publish(topic, json.dumps(command), qos=1)
  
    def update_device_properties(self, mac_address, properties, msg_id=None):
        """批量更新设备属性"""
        if msg_id is None:
            msg_id = int(time.time() * 1000)
  
        command = {
            "method": "update",
            "msg_id": msg_id
        }
        command.update(properties)
  
        topic = f"/drecv/{mac_address}"
        self.client.publish(topic, json.dumps(command), qos=1)

# 使用示例
controller = DeviceController()

# 控制TD01设备调光 (使用设备的MAC地址)
controller.set_device_property("aabbccddeeff", "power", 128)

# 控制自动锁开关
controller.set_device_property("112233445566", "open", 1)

# 设置距离传感器阈值
controller.update_device_properties("778899aabbcc", {
    "low_band": 80,
    "high_band": 120
})

# 查询电池电量
controller.get_device_property("aabbccddeeff", "battery")

# 向所有设备发送广播命令
controller.client.publish("/all", json.dumps({"method": "get", "key": "battery"}), qos=1)
```

### JavaScript示例 (Node.js)

```javascript
const mqtt = require('mqtt');

class DeviceController {
    constructor(brokerUrl = 'mqtt://localhost:1883') {
        this.client = mqtt.connect(brokerUrl);
  
        this.client.on('connect', () => {
            console.log('Connected to MQTT broker');
            this.client.subscribe('/dpub/+');
            this.client.subscribe('/all');
        });
  
        this.client.on('message', (topic, message) => {
            const payload = JSON.parse(message.toString());
            console.log(`Received from ${topic}:`, payload);
        });
    }
  
    setDeviceProperty(macAddress, key, value, msgId = null) {
        if (!msgId) msgId = Date.now();
  
        const command = {
            method: 'set',
            key: key,
            value: value,
            msg_id: msgId
        };
  
        const topic = `/drecv/${macAddress}`;
        this.client.publish(topic, JSON.stringify(command), { qos: 1 });
    }
  
    getDeviceProperty(macAddress, key, msgId = null) {
        if (!msgId) msgId = Date.now();
  
        const command = {
            method: 'get',
            key: key,
            msg_id: msgId
        };
  
        const topic = `/drecv/${macAddress}`;
        this.client.publish(topic, JSON.stringify(command), { qos: 1 });
    }
}

// 使用示例
const controller = new DeviceController();

// 控制设备 (使用设备的MAC地址)
setTimeout(() => {
    controller.setDeviceProperty('aabbccddeeff', 'power', 255);
    controller.setDeviceProperty('112233445566', 'open', 1);
    controller.getDeviceProperty('778899aabbcc', 'distance');
  
    // 向所有设备发送广播命令
    controller.client.publish('/all', JSON.stringify({method: 'get', key: 'battery'}), {qos: 1});
}, 1000);
```

---

## 版本历史

- **v1.1.0** (2026-01-30): 新增DZC01电子秤设备
- **v1.0.0** (2024-01-01): 初始版本，支持TD01、DIANJI、ZIDONGSUO、QTZ四种设备类型

---

## 联系信息

如有问题或建议，请联系开发团队。

**文档更新时间**: 2024-01-01
**API版本**: v1.0.0
