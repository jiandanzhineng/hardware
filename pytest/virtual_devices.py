#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
虚拟设备模拟器
基于ESP32设备的MQTT通信协议，模拟各种IoT设备的行为
"""

import json
import math
import time
import random
import struct
import threading
import paho.mqtt.client as mqtt
from abc import ABC, abstractmethod
from typing import Dict, Any, Optional
import logging

# 配置日志
logging.basicConfig(level=logging.INFO, format='%(asctime)s - %(name)s - %(levelname)s - %(message)s')

class BaseVirtualDevice(ABC):
    """虚拟设备基类"""
    
    def __init__(self, device_id: str, device_type: str, mqtt_broker: str = "localhost", mqtt_port: int = 1883):
        self.device_id = device_id
        self.device_type = device_type
        self.mqtt_broker = mqtt_broker
        self.mqtt_port = mqtt_port
        
        # MQTT客户端
        self.client = mqtt.Client()
        self.client.on_connect = self._on_connect
        self.client.on_message = self._on_message
        
        # 设备属性
        self.properties = {
            "device_type": {"value": device_type, "readable": True, "writeable": False},
            "sleep_time": {"value": 7200, "readable": True, "writeable": True},
            "battery": {"value": random.randint(80, 100), "readable": True, "writeable": False}
        }
        
        # MQTT主题
        self.publish_topic = f"/dpub/{device_id}"
        self.subscribe_topic = f"/drecv/{device_id}"
        
        # 运行状态
        self.running = False
        self.last_msg_time = time.time()
        
        # 日志记录器
        self.logger = logging.getLogger(f"{device_type}_{device_id}")
        
        # 心跳任务线程
        self.heartbeat_thread = None
        self.battery_thread = None
        
    def _on_connect(self, client, userdata, flags, rc):
        """MQTT连接回调"""
        if rc == 0:
            self.logger.info(f"Connected to MQTT broker")
            client.subscribe(self.subscribe_topic)
            self.logger.info(f"Subscribed to {self.subscribe_topic}")
            # 订阅公共topic
            client.subscribe("/all")
            self.logger.info(f"Subscribed to /all")
        else:
            self.logger.error(f"Failed to connect to MQTT broker, return code {rc}")
    
    def _on_message(self, client, userdata, msg):
        """MQTT消息接收回调"""
        try:
            topic = msg.topic
            payload = msg.payload.decode('utf-8')
            self.logger.info(f"Received message on {topic}: {payload}")
            
            data = json.loads(payload)
            self.last_msg_time = time.time()
            
            self._process_mqtt_message(data)
            
        except Exception as e:
            self.logger.error(f"Error processing message: {e}")
    
    def _process_mqtt_message(self, data: Dict[str, Any]):
        """处理MQTT消息"""
        method = data.get("method")
        msg_id = data.get("msg_id", -1)
        
        if method == "set":
            key = data.get("key")
            value = data.get("value")
            if key and key in self.properties and self.properties[key]["writeable"]:
                old_value = self.properties[key]["value"]
                self.properties[key]["value"] = value
                self.logger.info(f"Property {key} changed from {old_value} to {value}")
                self._on_property_changed(key, value, msg_id)
                
        elif method == "get":
            key = data.get("key")
            if key and key in self.properties:
                self._send_property_response(key, msg_id)
                
        elif method == "update":
            for key, value in data.items():
                if key not in ["method", "msg_id"] and key in self.properties and self.properties[key]["writeable"]:
                    old_value = self.properties[key]["value"]
                    self.properties[key]["value"] = value
                    self.logger.info(f"Property {key} updated from {old_value} to {value}")
                    self._on_property_changed(key, value, msg_id)
        else:
            # 处理动作
            self._on_action(data)
    
    def _send_property_response(self, property_name: str, msg_id: int):
        """发送属性响应"""
        if property_name in self.properties:
            response = {
                "method": "update",
                "msg_id": msg_id,
                "key": property_name,
                "value": self.properties[property_name]["value"]
            }
            self._publish_message(response)
    
    def _publish_message(self, data: Dict[str, Any]):
        """发布MQTT消息"""
        try:
            message = json.dumps(data)
            self.client.publish(self.publish_topic, message, qos=1)
            self.logger.debug(f"Published: {message}")
        except Exception as e:
            self.logger.error(f"Error publishing message: {e}")
    
    def _heartbeat_task(self):
        """心跳任务 - 定期上报所有属性"""
        while self.running:
            try:
                report_data = {"method": "report"}
                for prop_name, prop_info in self.properties.items():
                    if prop_info["readable"]:
                        report_data[prop_name] = prop_info["value"]
                
                self._publish_message(report_data)
                time.sleep(10)  # 每10秒上报一次
                
            except Exception as e:
                self.logger.error(f"Error in heartbeat task: {e}")
                time.sleep(1)
    
    def _battery_simulation_task(self):
        """电池电量模拟任务"""
        while self.running:
            try:
                # 模拟电池缓慢消耗
                current_battery = self.properties["battery"]["value"]
                if current_battery > 0:
                    # 每分钟随机消耗0-1%的电量
                    if random.random() < 0.1:  # 10%的概率消耗电量
                        self.properties["battery"]["value"] = max(0, current_battery - 1)
                
                time.sleep(60)  # 每分钟检查一次
                
            except Exception as e:
                self.logger.error(f"Error in battery simulation: {e}")
                time.sleep(1)
    
    def start(self):
        """启动虚拟设备"""
        try:
            self.logger.info(f"Starting {self.device_type} device {self.device_id}")
            self.client.connect(self.mqtt_broker, self.mqtt_port, 60)
            self.client.loop_start()
            
            self.running = True
            
            # 启动心跳任务
            self.heartbeat_thread = threading.Thread(target=self._heartbeat_task, daemon=True)
            self.heartbeat_thread.start()
            
            # 启动电池模拟任务
            self.battery_thread = threading.Thread(target=self._battery_simulation_task, daemon=True)
            self.battery_thread.start()
            
            # 调用设备特定的初始化
            self._device_init()
            
            self.logger.info(f"Device {self.device_id} started successfully")
            
        except Exception as e:
            self.logger.error(f"Error starting device: {e}")
    
    def stop(self):
        """停止虚拟设备"""
        self.logger.info(f"Stopping device {self.device_id}")
        self.running = False
        
        if self.heartbeat_thread:
            self.heartbeat_thread.join(timeout=1)
        if self.battery_thread:
            self.battery_thread.join(timeout=1)
            
        self.client.loop_stop()
        self.client.disconnect()
    
    def send_action(self, action: str, **kwargs):
        """发送动作消息"""
        action_data = {
            "method": "action",
            "action": action
        }
        action_data.update(kwargs)
        self._publish_message(action_data)
    
    @abstractmethod
    def _device_init(self):
        """设备特定的初始化"""
        pass
    
    @abstractmethod
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """属性变化回调"""
        pass
    
    @abstractmethod
    def _on_action(self, data: Dict[str, Any]):
        """动作处理回调"""
        pass


class TD01Device(BaseVirtualDevice):
    """TD01设备 - 单路调光插座"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "TD01", **kwargs)
        
        # TD01特有属性
        self.properties.update({
            "power": {"value": 0, "readable": True, "writeable": True}   # 0-255
        })
        
        # 按键模拟线程
        self.button_thread = None
    
    def _device_init(self):
        """TD01设备初始化"""
        self.logger.info("TD01 device initialized with power=0")
        
        # GUI控制模式下不启动自动按键模拟
        # self.button_thread = threading.Thread(target=self._button_simulation_task, daemon=True)
        # self.button_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """TD01属性变化处理"""
        if property_name == "power":
            self.logger.info(f"Power set to {value} (PWM duty cycle)")
            # 模拟PWM控制
    
    def _on_action(self, data: Dict[str, Any]):
        """TD01动作处理"""
        pass
    
    def _button_simulation_task(self):
        """按键模拟任务"""
        while self.running:
            try:
                # 随机模拟按键点击 (每30-120秒随机触发一次)
                time.sleep(random.randint(30, 120))
                if self.running:
                    self.send_action("key_boot_clicked")
                    self.logger.info("Simulated button click")
                    
            except Exception as e:
                self.logger.error(f"Error in button simulation: {e}")


class DianjiDevice(BaseVirtualDevice):
    """电击设备"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "DIANJI", **kwargs)
        
        # 电击设备特有属性
        self.properties.update({
            "voltage": {"value": 0, "readable": True, "writeable": True},     # 目标电压
            "delay": {"value": 5, "readable": True, "writeable": True},       # 延时
            "shock": {"value": 0, "readable": True, "writeable": True}       # 电击开关
        })
        
        # 内部状态
        self.current_voltage = 0.0
        self.target_voltage = 0.0
        self.voltage_thread = None
    
    def _device_init(self):
        """电击设备初始化"""
        self.logger.info("DIANJI device initialized")
        
        # 启动电压控制任务
        self.voltage_thread = threading.Thread(target=self._voltage_control_task, daemon=True)
        self.voltage_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """电击设备属性变化处理"""
        if property_name == "voltage":
            self.target_voltage = float(value)
            self.current_voltage = float(value)
            self.properties["voltage"]["value"] = int(self.current_voltage)
            self.logger.info(f"Voltage set to {value}V")
        elif property_name == "shock":
            if value:
                self.logger.warning("SHOCK ACTIVATED!")
            else:
                self.logger.info("Shock deactivated")
        elif property_name == "delay":
            self.logger.info(f"Delay set to {value}s")
    
    def _on_action(self, data: Dict[str, Any]):
        """电击设备动作处理"""
        pass
    
    def _voltage_control_task(self):
        """电压监测任务 - 电压设置时已直接到位，这里仅保持状态同步"""
        while self.running:
            try:
                # 电压直接跟随目标值，无渐变爬升
                self.current_voltage = self.target_voltage
                self.properties["voltage"]["value"] = int(self.current_voltage)

                time.sleep(1)

            except Exception as e:
                self.logger.error(f"Error in voltage control: {e}")


class PJ01Device(BaseVirtualDevice):
    """PJ01 PWM电机控制设备"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "PJ01", **kwargs)
        
        # PJ01设备特有属性（按文档：使用power 0-255，映射到PWM占空比）
        self.properties.update({
            "power": {"value": 0, "readable": True, "writeable": True},
            "pwm_duty": {"value": 1023, "readable": True, "writeable": False}
        })
        
        # 移除电池属性，因为PJ01设备没有电池
        if "battery" in self.properties:
            del self.properties["battery"]
        
        # 内部状态
        self.current_pwm_duty = 0
        self.pwm_thread = None
    
    def _device_init(self):
        """PJ01设备初始化"""
        self.logger.info("PJ01 PWM motor control device initialized")
        
        # 启动PWM控制任务
        self.pwm_thread = threading.Thread(target=self._pwm_control_task, daemon=True)
        self.pwm_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """PJ01设备属性变化处理"""
        if property_name == "power":
            try:
                p = int(value)
            except Exception:
                p = 0
            if p < 0:
                p = 0
            if p > 255:
                p = 255
            duty = 1023 - p * 4
            if duty < 0:
                duty = 0
            if duty > 1023:
                duty = 1023
            self.current_pwm_duty = duty
            if "pwm_duty" in self.properties:
                self.properties["pwm_duty"]["value"] = duty
            self.logger.info(f"Power set to {p}, PWM duty={duty}")
    
    def _on_action(self, data: Dict[str, Any]):
        """PJ01设备动作处理"""
        method = data.get("method")
        if method == "motor_control":
            duty = data.get("duty", 0)
            if 0 <= duty <= 1023:
                self.properties["pwm_duty"]["value"] = duty
                self.current_pwm_duty = duty
                self.logger.info(f"Motor control action: PWM duty set to {duty}")
            else:
                self.logger.error(f"Invalid motor control duty: {duty}")
    
    def _pwm_control_task(self):
        """PWM控制任务 - 模拟电机控制"""
        while self.running:
            try:
                if "pwm_duty" in self.properties:
                    self.properties["pwm_duty"]["value"] = self.current_pwm_duty
                if self.current_pwm_duty > 0:
                    motor_speed_percent = self.current_pwm_duty / 1023 * 100
                    if motor_speed_percent > 80:
                        self.logger.debug(f"Motor running at high speed: {motor_speed_percent:.1f}%")
                    elif motor_speed_percent > 30:
                        self.logger.debug(f"Motor running at medium speed: {motor_speed_percent:.1f}%")
                    else:
                        self.logger.debug(f"Motor running at low speed: {motor_speed_percent:.1f}%")
                time.sleep(2)
            except Exception as e:
                self.logger.error(f"Error in PWM control: {e}")
    
    def _battery_simulation_task(self):
        """重写电池模拟任务 - PJ01设备没有电池"""
        # PJ01设备没有电池，所以不需要电池模拟
        pass


class ZidongsuoDevice(BaseVirtualDevice):
    """自动锁设备"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "ZIDONGSUO", **kwargs)
        
        # 自动锁特有属性
        self.properties.update({
            "open": {"value": 0, "readable": True, "writeable": True}  # 0=关闭, 1=打开
        })
        
        # 按键模拟线程
        self.button_thread = None
    
    def _device_init(self):
        """自动锁设备初始化"""
        self.logger.info("ZIDONGSUO device initialized - lock closed")
        
        # GUI控制模式下不启动自动按键模拟
        # self.button_thread = threading.Thread(target=self._button_simulation_task, daemon=True)
        # self.button_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """自动锁属性变化处理"""
        if property_name == "open":
            if value:
                self.logger.info("Lock OPENED - Servo angle: 0°, LED OFF")
            else:
                self.logger.info("Lock CLOSED - Servo angle: 180°, LED ON")
    
    def _on_action(self, data: Dict[str, Any]):
        """自动锁动作处理"""
        pass
    
    def _button_simulation_task(self):
        """按键模拟任务"""
        while self.running:
            try:
                # 随机模拟按键点击 (每60-300秒随机触发一次)
                time.sleep(random.randint(60, 300))
                if self.running:
                    self.send_action("key_clicked")
                    self.logger.info("Simulated button click")
                    
            except Exception as e:
                self.logger.error(f"Error in button simulation: {e}")


class QiyaDevice(BaseVirtualDevice):
    """气压检测设备"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "QIYA", **kwargs)
        
        # 气压设备特有属性
        self.properties.update({
            "pressure": {"value": 22.0, "readable": True, "writeable": True},
            "temperature": {"value": 25.0, "readable": True, "writeable": False},
            "report_delay_ms": {"value": 5000, "readable": True, "writeable": True}
        })
        
        # 内部状态
        self.current_pressure = self.properties["pressure"]["value"]
        self.current_temperature = self.properties["temperature"]["value"]
        
        # 任务线程
        self.pressure_thread = None
        
    def _device_init(self):
        """设备初始化"""
        self.logger.info("Initializing QIYA pressure sensor device")
        
        # 启动气压数据模拟任务
        self.pressure_thread = threading.Thread(target=self._pressure_simulation_task, daemon=True)
        self.pressure_thread.start()
        
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """属性变化处理"""
        if property_name == "report_delay_ms":
            self.logger.info(f"Report delay set to {value}ms")
        elif property_name == "pressure":
            try:
                self.current_pressure = float(value)
                self.logger.info(f"Pressure set to {self.current_pressure} hPa")
            except Exception:
                # 保底，防止无效输入导致异常
                self.logger.warning(f"Invalid pressure value: {value}")
                
    def _on_action(self, data: Dict[str, Any]):
        """动作处理"""
        # QIYA设备不再支持校准动作
        pass
            
    def _pressure_simulation_task(self):
        """气压数据模拟任务"""
        while self.running:
            try:
                # 模拟气压变化 (1000-1030 hPa)
                pressure_change = random.uniform(-2.0, 2.0) * 0.1
                self.current_pressure = max(20.0, min(24.0, self.current_pressure + pressure_change))
                
                # 模拟温度变化 (15-35°C)
                temp_change = random.uniform(-1.0, 1.0)
                self.current_temperature = max(15.0, min(35.0, self.current_temperature + temp_change))
                
                # 更新属性
                self.properties["pressure"]["value"] = round(self.current_pressure, 2)
                self.properties["temperature"]["value"] = round(self.current_temperature, 1)
                
                # 发布数据
                report_data = {
                    "method":"update" ,
                    "pressure": self.properties["pressure"]["value"],
                    "temperature": self.properties["temperature"]["value"]
                    
                }
                self._publish_message(report_data)
                
                interval_s = float(self.properties["report_delay_ms"]["value"]) / 1000.0
                elapsed = 0.0
                step = 0.1
                while self.running:
                    current = float(self.properties["report_delay_ms"]["value"]) / 1000.0
                    if elapsed >= current:
                        break
                    sleep_sec = step if (current - elapsed) > step else (current - elapsed)
                    if sleep_sec > 0:
                        time.sleep(sleep_sec)
                        elapsed += sleep_sec
                
            except Exception as e:
                self.logger.error(f"Error in pressure simulation: {e}")
                time.sleep(1)


class QTZDevice(BaseVirtualDevice):
    """QTZ设备 - VL6180X激光距离传感器 + 双按钮"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "QTZ", **kwargs)
        
        # QTZ特有属性
        self.properties.update({
            "distance": {"value": 100.0, "readable": True, "writeable": True},        # 当前距离(mm)
            "report_delay_ms": {"value": 10000, "readable": True, "writeable": True}, # 上报间隔
            "low_band": {"value": 60, "readable": True, "writeable": True},          # 低阈值
            "high_band": {"value": 150, "readable": True, "writeable": True},        # 高阈值
            "button0": {"value": 0, "readable": True, "writeable": False},        # 按钮0状态 (0=释放, 1=按下)
            "button1": {"value": 0, "readable": True, "writeable": False}         # 按钮1状态 (0=释放, 1=按下)
        })
        
        # 内部状态
        self.distance_thread = None
        self.report_thread = None
        self.button_thread = None
        self.current_distance = 100.0
        self.average_distance = 100.0
        self.low_state_flag = False
        self.high_state_flag = False
        
        # VL6180X传感器特性
        self.sensor_noise = 2.0  # 传感器噪声
        self.measurement_range = (10, 500)  # VL6180X测量范围10-500mm
    
    def _device_init(self):
        """QTZ设备初始化"""
        self.logger.info("QTZ device initialized - VL6180X sensor and buttons ready")
        
        # 启动距离检测任务
        self.distance_thread = threading.Thread(target=self._distance_detection_task, daemon=True)
        self.distance_thread.start()
        
        # 启动距离上报任务（模拟qtz.c中的report_distance_task）
        self.report_thread = threading.Thread(target=self._distance_report_task, daemon=True)
        self.report_thread.start()
        
        # GUI控制模式下不启动自动按键模拟
        # self.button_thread = threading.Thread(target=self._button_simulation_task, daemon=True)
        # self.button_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        """QTZ属性变化处理"""
        if property_name == "low_band":
            self.logger.info(f"Low threshold set to {value}mm")
        elif property_name == "high_band":
            self.logger.info(f"High threshold set to {value}mm")
        elif property_name == "report_delay_ms":
            self.logger.info(f"Report delay set to {value}ms")
        elif property_name == "button0":
            state = "pressed" if value else "released"
            self.logger.info(f"Button 0 {state}")
        elif property_name == "button1":
            state = "pressed" if value else "released"
            self.logger.info(f"Button 1 {state}")
    
    def _on_action(self, data: Dict[str, Any]):
        """QTZ动作处理"""
        method = data.get("method")
        if method == "low":
            self.logger.warning(f"Distance LOW event triggered - current distance: {self.current_distance:.1f}mm")
        elif method == "high":
            self.logger.warning(f"Distance HIGH event triggered - current distance: {self.current_distance:.1f}mm")
        elif method == "button0_pressed":
            self.logger.info("Button 0 pressed event")
        elif method == "button0_released":
            self.logger.info("Button 0 released event")
        elif method == "button1_pressed":
            self.logger.info("Button 1 pressed event")
        elif method == "button1_released":
            self.logger.info("Button 1 released event")
    
    def _distance_detection_task(self):
        """VL6180X距离检测任务"""
        while self.running:
            try:
                # 模拟VL6180X传感器的距离变化
                # 添加传感器噪声和更真实的变化模式
                noise = random.uniform(-self.sensor_noise, self.sensor_noise)
                self.current_distance = float(self.properties["distance"]["value"])
                
                # 模拟物体移动：缓慢变化 + 偶尔快速变化
                if random.random() < 0.05:  # 5%概率快速变化（物体快速移动）
                    self.current_distance += random.uniform(-50, 50)
                else:  # 95%概率缓慢变化
                    self.current_distance += random.uniform(-2, 2)
                
                # 限制在VL6180X测量范围内
                self.current_distance = max(self.measurement_range[0], 
                                          min(self.measurement_range[1], self.current_distance))
                
                # 添加传感器噪声
                measured_distance = self.current_distance + noise
                measured_distance = max(self.measurement_range[0], 
                                      min(self.measurement_range[1], measured_distance))
                
                # 计算平均值（模拟C代码中的滤波）
                self.average_distance = measured_distance
                
                # 更新距离属性
                self.properties["distance"]["value"] = round(measured_distance, 1)
                
                # 检查阈值触发（使用平均值，如C代码中的逻辑）
                low_band = self.properties["low_band"]["value"]
                high_band = self.properties["high_band"]["value"]
                
                # 低阈值检测（带滞回，防止抖动）
                if not self.low_state_flag:
                    if self.average_distance < low_band:
                        self.low_state_flag = True
                        self._publish_message({"method": "low"})
                        self.logger.warning(f"Distance LOW triggered: avg={self.average_distance:.1f}mm < {low_band}mm")
                else:
                    if self.average_distance > low_band + 10:  # 滞回10mm
                        self.low_state_flag = False
                        self.logger.info(f"Distance LOW cleared: avg={self.average_distance:.1f}mm > {low_band + 10}mm")
                
                # 高阈值检测（带滞回，防止抖动）
                if not self.high_state_flag:
                    if self.average_distance > high_band:
                        self.high_state_flag = True
                        self._publish_message({"method": "high"})
                        self.logger.warning(f"Distance HIGH triggered: avg={self.average_distance:.1f}mm > {high_band}mm")
                else:
                    if self.average_distance < high_band - 10:  # 滞回10mm
                        self.high_state_flag = False
                        self.logger.info(f"Distance HIGH cleared: avg={self.average_distance:.1f}mm < {high_band - 10}mm")
                
                # VL6180X传感器100ms读取间隔
                time.sleep(0.1)
                
            except Exception as e:
                 self.logger.error(f"Error in distance detection: {e}")
                 time.sleep(1)
    
    def _distance_report_task(self):
        """距离上报任务 - 模拟qtz.c中的report_distance_task"""
        while self.running:
            try:
                # 上报距离属性（模拟get_property("distance", 0)）
                self._send_property_response("distance", 0)
                
                # 按照report_delay_ms间隔等待
                report_delay_ms = self.properties["report_delay_ms"]["value"]
                time.sleep(report_delay_ms / 1000.0)  # 转换为秒
                
            except Exception as e:
                self.logger.error(f"Error in distance report: {e}")
                time.sleep(1)
    
    def _button_simulation_task(self):
        """按钮模拟任务 - 随机触发按钮事件"""
        while self.running:
            try:
                wait_time = 5
                time.sleep(wait_time)
                
                if not self.running:
                    break
                
                # 随机选择按钮（IO2或IO3）
                button_name = random.choice(["button0", "button1"])
                button_gpio = "0" if button_name == "button0" else "1"
                
                # 模拟按钮按下
                self.properties[button_name]["value"] = 1
                self.logger.info(f"Button {button_gpio} pressed (simulated)")
                self._send_property_response(button_name, 0)
                
                press_duration = 5
                time.sleep(press_duration)
                
                # 模拟按钮释放
                self.properties[button_name]["value"] = 0
                self.logger.info(f"Button {button_gpio} released (simulated)")
                self._send_property_response(button_name, 0)
                
            except Exception as e:
                self.logger.error(f"Error in button simulation: {e}")
                time.sleep(1)


class DZC01Device(BaseVirtualDevice):
    """DZC01电子秤设备"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "DZC01", **kwargs)
        self.properties.update({
            "weight": {"value": 0.0, "readable": True, "writeable": True},
            "report_delay_ms": {"value": 500, "readable": True, "writeable": True},
            "display_mode": {"value": 1, "readable": True, "writeable": True},
            "display_on": {"value": 1, "readable": True, "writeable": True},
            "display_contrast": {"value": 255, "readable": True, "writeable": True},
            "line1_text": {"value": "", "readable": True, "writeable": True},
            "line2_text": {"value": "", "readable": True, "writeable": True}
        })
        self.current_weight = 0.0
        self.weight_thread = None
        self.report_thread = None
    
    def _device_init(self):
        self.weight_thread = threading.Thread(target=self._weight_simulation_task, daemon=True)
        self.weight_thread.start()
        self.report_thread = threading.Thread(target=self._weight_report_task, daemon=True)
        self.report_thread.start()
    
    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "report_delay_ms":
            try:
                v = int(value)
            except Exception:
                v = 500
            if v < 100:
                v = 100
            if v > 5000:
                v = 5000
            self.properties["report_delay_ms"]["value"] = v
        elif property_name in ["display_mode", "display_contrast"]:
            try:
                v = int(value)
            except Exception:
                v = self.properties[property_name]["value"]
            self.properties[property_name]["value"] = v
        elif property_name in ["display_on"]:
            self.properties[property_name]["value"] = 1 if int(value) != 0 else 0
        elif property_name in ["line1_text", "line2_text"]:
            self.properties[property_name]["value"] = str(value)[:32]
    
    def _on_action(self, data: Dict[str, Any]):
        action = data.get("action")
        if action == "key_clicked":
            pass
    
    def _weight_simulation_task(self):
        while self.running:
            try:
                base = float(self.properties["weight"]["value"])
                drift = random.uniform(-5.0, 5.0)
                noise = random.uniform(-1.0, 1.0)
                w = base + drift + noise
                if w < 0.0:
                    w = 0.0
                if w > 5000.0:
                    w = 5000.0
                self.current_weight = w
                self.properties["weight"]["value"] = round(w, 2)
                time.sleep(0.2)
            except Exception as e:
                self.logger.error(f"Error in weight simulation: {e}")
                time.sleep(1)
    
    def _weight_report_task(self):
        while self.running:
            try:
                self._send_property_response("weight", 0)
                delay = int(self.properties["report_delay_ms"]["value"])
                time.sleep(max(0.1, delay / 1000.0))
            except Exception as e:
                self.logger.error(f"Error in weight report: {e}")
                time.sleep(1)


class CUNZHI01Device(BaseVirtualDevice):
    """CUNZHI01设备 (跳蛋 + 压力监测 + 电脉冲)"""
    
    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "CUNZHI01", **kwargs)
        
        # 属性对齐 CUNZHI01.c / 设备定义
        self.properties.update({
            "power": {"value": 0, "readable": True, "writeable": True},
            "voltage": {"value": 0, "readable": True, "writeable": True},
            "shock": {"value": 0, "readable": True, "writeable": True},
            "delay": {"value": 30, "readable": True, "writeable": True},
            "safe": {"value": 1, "readable": True, "writeable": True},
            "pressure": {"value": 0.0, "readable": True, "writeable": False},
            "pressure1": {"value": 0.0, "readable": True, "writeable": False},
            "report_delay_ms": {"value": 5000, "readable": True, "writeable": True},
            "game_mode": {"value": 0, "readable": True, "writeable": True},
            "game_duration": {"value": 0, "readable": True, "writeable": True},
            "game_fly_dur": {"value": 60, "readable": True, "writeable": True},
            "game_e_vol": {"value": 0, "readable": True, "writeable": True},
            "game_e_dur": {"value": 0, "readable": True, "writeable": True},
            "game_p1_thresh": {"value": 0.0, "readable": True, "writeable": True},
            "game_p2_thresh": {"value": 0.0, "readable": True, "writeable": True},
            "game_m_dur": {"value": 0, "readable": True, "writeable": True},
            "game_m_power": {"value": 0, "readable": True, "writeable": True},
            "game_m_step": {"value": 0, "readable": True, "writeable": True},
            "game_cooldown": {"value": 0, "readable": True, "writeable": True},
            "game_kegel_t": {"value": 0, "readable": True, "writeable": True},
            "game_cz_count": {"value": 0, "readable": True, "writeable": True},
        })
        self.report_thread = None
        self.gameplay_thread = None
        self._reset_game_state()
        
    def _reset_game_state(self):
        self._game_start_time = 0.0
        self._active_e_stim_end = 0.0
        self._active_motor_end = 0.0
        self._cooldown_end_time = 0.0
        self._current_motor_power = 0.0
        self._no_kegel_time_ms = 0
        self._last_game_mode = 0
        self._cunzhi_count_armed = True
        self._cunzhi_below_threshold_since = 0.0

    def _max_voltage(self) -> int:
        return 36 if int(self.properties["safe"]["value"]) == 1 else 75

    def _clamp_voltage(self, value: Any) -> int:
        try:
            v = int(value)
        except Exception:
            v = 0
        return max(0, min(self._max_voltage(), v))

    def set_sensor_pressure(self, channel: str, value: Any):
        if channel not in ("pressure", "pressure1"):
            return
        try:
            v = float(value)
        except Exception:
            return
        self.properties[channel]["value"] = max(0.0, v)

    def _device_init(self):
        self.logger.info("CUNZHI01 device initialized")
        self.report_thread = threading.Thread(target=self._report_task, daemon=True)
        self.report_thread.start()
        self.gameplay_thread = threading.Thread(target=self._gameplay_task, daemon=True)
        self.gameplay_thread.start()

    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "power":
            try:
                p = int(value)
            except Exception:
                p = 0
            self.properties["power"]["value"] = max(0, min(255, p))
            self.logger.info(f"Motor Power set to {self.properties['power']['value']}")
        elif property_name == "voltage":
            self.properties["voltage"]["value"] = self._clamp_voltage(value)
            self.logger.info(f"Pulse Voltage set to {self.properties['voltage']['value']}")
        elif property_name == "safe":
            self.properties["safe"]["value"] = 1 if int(value) != 0 else 0
            self.properties["voltage"]["value"] = self._clamp_voltage(
                self.properties["voltage"]["value"])
        elif property_name == "shock":
            self.properties["shock"]["value"] = 1 if int(value) != 0 else 0
        elif property_name == "report_delay_ms":
            try:
                d = int(value)
            except Exception:
                d = 5000
            self.properties["report_delay_ms"]["value"] = max(100, min(10000, d))

    def _on_action(self, data: Dict[str, Any]):
        pass

    def _report_task(self):
        """定期上报任务"""
        while self.running:
            try:
                report_data = {
                    "method": "update",
                    "pressure": self.properties["pressure"]["value"],
                    "pressure1": self.properties["pressure1"]["value"],
                    "battery": self.properties["battery"]["value"],
                    "game_cz_count": self.properties["game_cz_count"]["value"],
                }
                self._publish_message(report_data)
                
                delay = int(self.properties["report_delay_ms"]["value"])
                time.sleep(max(0.1, delay / 1000.0))
            except Exception:
                time.sleep(1)

    def _gameplay_task(self):
        while self.running:
            try:
                self._gameplay_tick()
                time.sleep(0.1)
            except Exception as e:
                self.logger.error(f"Error in gameplay: {e}")
                time.sleep(0.1)

    def _apply_outputs(self, power=None, voltage=None, shock=None):
        if power is not None:
            self.properties["power"]["value"] = max(0, min(255, int(power)))
        if voltage is not None:
            self.properties["voltage"]["value"] = self._clamp_voltage(voltage)
        if shock is not None:
            self.properties["shock"]["value"] = 1 if int(shock) != 0 else 0

    def _on_game_mode_changed(self, now: float, mode: int):
        self._last_game_mode = mode
        self._game_start_time = now
        self._active_e_stim_end = 0.0
        self._active_motor_end = 0.0
        self._cooldown_end_time = 0.0
        self._current_motor_power = 0.0
        self._no_kegel_time_ms = 0
        self._cunzhi_count_armed = True
        self._cunzhi_below_threshold_since = 0.0
        self.properties["game_cz_count"]["value"] = 0
        self._apply_outputs(power=0, voltage=0, shock=0)

    def _gameplay_tick(self):
        now = time.time()
        mode = int(self.properties["game_mode"]["value"])
        if mode != self._last_game_mode:
            self._on_game_mode_changed(now, mode)
        if mode == 0:
            return
        duration_s = int(self.properties["game_duration"]["value"])
        if duration_s > 0 and (now - self._game_start_time) > duration_s:
            self.properties["game_mode"]["value"] = 0
            self._apply_outputs(power=0, voltage=0, shock=0)
            return
        if mode == 1:
            self._tick_edging(now, duration_s)
        elif mode == 2:
            self._tick_kegel(now)

    def _tick_edging(self, now: float, duration_s: int):
        p1 = float(self.properties["pressure"]["value"])
        p1_thresh = float(self.properties["game_p1_thresh"]["value"])
        e_dur = int(self.properties["game_e_dur"]["value"])
        e_vol = int(self.properties["game_e_vol"]["value"])
        m_step = int(self.properties["game_m_step"]["value"])
        cooldown = int(self.properties["game_cooldown"]["value"])
        fly_dur_s = int(self.properties["game_fly_dur"]["value"])
        if p1 < p1_thresh:
            if self._cunzhi_below_threshold_since == 0.0:
                self._cunzhi_below_threshold_since = now
            elif (not self._cunzhi_count_armed and
                  now - self._cunzhi_below_threshold_since >= 5.0):
                self._cunzhi_count_armed = True
        else:
            self._cunzhi_below_threshold_since = 0.0
        is_flying = False
        if duration_s > 0 and fly_dur_s > 0:
            remaining = duration_s - (now - self._game_start_time)
            is_flying = 0 < remaining <= fly_dur_s
        if now < self._cooldown_end_time:
            if now > self._active_e_stim_end:
                self._apply_outputs(shock=0, voltage=0)
            self._current_motor_power = 0
            self._apply_outputs(power=0)
            return
        if p1 > p1_thresh and not is_flying:
            self._current_motor_power = 0
            self._apply_outputs(power=0, voltage=e_vol, shock=1)
            self._active_e_stim_end = now + e_dur / 1000.0
            self._cooldown_end_time = self._active_e_stim_end + cooldown / 1000.0
            if self._cunzhi_count_armed:
                self.properties["game_cz_count"]["value"] += 1
                self._cunzhi_count_armed = False
            return
        self._current_motor_power = min(255.0, self._current_motor_power + m_step * 0.1)
        self._apply_outputs(power=int(self._current_motor_power))

    def _tick_kegel(self, now: float):
        p1 = float(self.properties["pressure"]["value"])
        p2 = float(self.properties["pressure1"]["value"])
        p1_thresh = float(self.properties["game_p1_thresh"]["value"])
        p2_thresh = float(self.properties["game_p2_thresh"]["value"])
        e_dur = int(self.properties["game_e_dur"]["value"])
        e_vol = int(self.properties["game_e_vol"]["value"])
        m_dur = int(self.properties["game_m_dur"]["value"])
        m_power = int(self.properties["game_m_power"]["value"])
        cooldown = int(self.properties["game_cooldown"]["value"])
        kegel_t = int(self.properties["game_kegel_t"]["value"])
        if p1 < p1_thresh:
            self._no_kegel_time_ms += 100
        else:
            self._no_kegel_time_ms = 0
        if now < self._cooldown_end_time:
            if now > self._active_e_stim_end:
                self._apply_outputs(shock=0, voltage=0)
            if now > self._active_motor_end:
                self._apply_outputs(power=0)
            self._no_kegel_time_ms = 0
            return
        cond_tiptoe = p2 > p2_thresh
        cond_kegel = self._no_kegel_time_ms >= kegel_t
        triggered = False
        if cond_tiptoe or cond_kegel:
            self._apply_outputs(voltage=e_vol, shock=1)
            self._active_e_stim_end = now + e_dur / 1000.0
            triggered = True
        if cond_kegel:
            self._apply_outputs(power=m_power)
            self._active_motor_end = now + m_dur / 1000.0
            triggered = True
        if triggered:
            punish_end = max(self._active_e_stim_end, self._active_motor_end)
            self._cooldown_end_time = punish_end + cooldown / 1000.0
            self._no_kegel_time_ms = 0


class RT01Device(BaseVirtualDevice):
    """RT01 乳头按摩：气泵 + 气压 + 电机"""

    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "RT01", **kwargs)
        self.properties.update({
            "pressure": {"value": 0.0, "readable": True, "writeable": False},
            "target_pressure": {"value": 0.0, "readable": True, "writeable": True},
            "min_pressure": {"value": -40.0, "readable": True, "writeable": True},
            "deflate": {"value": 0, "readable": True, "writeable": True},
            "motor": {"value": 0, "readable": True, "writeable": True},
        })
        self._suck_hold = False
        self._sine_mode = False
        self._motor_cycle = 0
        self._sine_start = 0.0
        self._loop_thread = None

    def _device_init(self):
        self._loop_thread = threading.Thread(target=self._control_loop, daemon=True)
        self._loop_thread.start()

    def _clamp_pressures(self):
        min_p = max(-40.0, min(0.0, float(self.properties["min_pressure"]["value"])))
        self.properties["min_pressure"]["value"] = min_p
        target = float(self.properties["target_pressure"]["value"])
        target = max(min_p, min(40.0, target))
        self.properties["target_pressure"]["value"] = target

    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "motor":
            try:
                speed = max(-100, min(100, int(value)))
            except Exception:
                speed = 0
            self.properties["motor"]["value"] = speed
            self._sine_mode = False
            self._motor_cycle = 1 if speed > 0 else (2 if speed < 0 else 0)
        elif property_name == "deflate":
            self.properties["deflate"]["value"] = 1 if int(value) else 0
        elif property_name in ("target_pressure", "min_pressure"):
            self._clamp_pressures()

    def _on_action(self, data: Dict[str, Any]):
        if data.get("action") == "key_clicked":
            pass

    def _control_loop(self):
        while self.running:
            try:
                p = float(self.properties["pressure"]["value"])
                target = float(self.properties["target_pressure"]["value"])
                min_p = float(self.properties["min_pressure"]["value"])
                deflate = int(self.properties["deflate"]["value"]) != 0
                if deflate:
                    p = min(0.0, p + 1.5)
                elif p > min_p and (self._suck_hold or p > target):
                    p = max(min_p, p - 1.0)
                self.properties["pressure"]["value"] = round(p, 2)
                time.sleep(0.1)
            except Exception as e:
                self.logger.error(f"RT01 loop error: {e}")
                time.sleep(1)


class DAN01Device(BaseVirtualDevice):
    """DAN01 十轴姿态传感器。"""

    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "DAN01", **kwargs)
        self.properties.update({
            "report_delay_ms": {"value": 200, "readable": True, "writeable": True},
            "accel": {"value": "000000000000", "readable": True, "writeable": False},
            "gyro": {"value": "000000000000", "readable": True, "writeable": False},
            "mag": {"value": "000000000000", "readable": True, "writeable": False},
            "quat": {"value": "0080000000000000", "readable": True, "writeable": False},
            "temperature": {"value": 25.0, "readable": True, "writeable": False},
            "height": {"value": 0.0, "readable": True, "writeable": False},
            "button0": {"value": 0, "readable": True, "writeable": False},
            "mag_accuracy": {"value": 3, "readable": True, "writeable": False},
        })
        self.mag_calibrating = False
        self._attitude_thread = None

    @staticmethod
    def _pack_i16(values):
        raw = []
        for value in values:
            raw.append(max(-32768, min(32767, int(round(value)))))
        return struct.pack("<" + "h" * len(raw), *raw).hex()

    @classmethod
    def _build_attitude_sample(cls, elapsed):
        roll = math.radians(22.0 * math.sin(elapsed * 0.9))
        pitch = math.radians(14.0 * math.sin(elapsed * 0.63))
        yaw = math.radians((elapsed * 18.0) % 360.0)
        cr, sr = math.cos(roll / 2), math.sin(roll / 2)
        cp, sp = math.cos(pitch / 2), math.sin(pitch / 2)
        cy, sy = math.cos(yaw / 2), math.sin(yaw / 2)
        quat = (
            cr * cp * cy + sr * sp * sy,
            sr * cp * cy - cr * sp * sy,
            cr * sp * cy + sr * cp * sy,
            cr * cp * sy - sr * sp * cy,
        )
        return {
            "accel": cls._pack_i16((
                math.sin(pitch) * 9.81 / 0.00478515625,
                -math.sin(roll) * 9.81 / 0.00478515625,
                math.cos(roll) * math.cos(pitch) * 9.81 / 0.00478515625,
            )),
            "gyro": cls._pack_i16((
                20 * math.cos(elapsed * 0.9) / 0.0625,
                9 * math.cos(elapsed * 0.63) / 0.0625,
                18 / 0.0625,
            )),
            "mag": cls._pack_i16((28 / 0.006103515625, 4 / 0.006103515625, 36 / 0.006103515625)),
            "quat": cls._pack_i16(value / 0.000030517578125 for value in quat),
            "temperature": round(25.0 + math.sin(elapsed / 20), 2),
            "height": round(12.0 + math.sin(elapsed / 8) * 0.2, 3),
            "button0": 0,
            "mag_accuracy": 3,
        }

    def _device_init(self):
        self._attitude_thread = threading.Thread(target=self._attitude_loop, daemon=True)
        self._attitude_thread.start()

    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "report_delay_ms":
            self.properties[property_name]["value"] = max(50, min(10000, int(value)))

    def _on_action(self, data: Dict[str, Any]):
        action = data.get("action")
        if action == "mag_cal_start":
            self.mag_calibrating = True
        elif action == "mag_cal_end":
            self.mag_calibrating = False

    def _attitude_loop(self):
        started = time.monotonic()
        while self.running:
            try:
                sample = self._build_attitude_sample(time.monotonic() - started)
                for key, value in sample.items():
                    self.properties[key]["value"] = value
                self._publish_message({"method": "update", **sample})
                time.sleep(self.properties["report_delay_ms"]["value"] / 1000.0)
            except Exception as e:
                self.logger.error(f"DAN01 loop error: {e}")
                time.sleep(1)


class HX01Device(BaseVirtualDevice):
    """HX01 呼吸监测模块。"""

    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "HX01", **kwargs)
        self.properties.update({
            "report_delay_ms": {"value": 200, "readable": True, "writeable": True},
            "breath_state": {"value": 0, "readable": True, "writeable": False},
            "breath_intensity": {"value": 0, "readable": True, "writeable": False},
            "sensitivity": {"value": 50, "readable": True, "writeable": True},
            "breath_action_en": {"value": 0, "readable": True, "writeable": True},
            "button0": {"value": 0, "readable": True, "writeable": False},
        })
        self.calibrating_noise = False
        self._breath_thread = None

    def _device_init(self):
        self._breath_thread = threading.Thread(target=self._breath_loop, daemon=True)
        self._breath_thread.start()

    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "report_delay_ms":
            self.properties[property_name]["value"] = max(50, min(10000, int(value)))
        elif property_name == "sensitivity":
            self.properties[property_name]["value"] = max(0, min(100, int(value)))
        elif property_name == "breath_action_en":
            self.properties[property_name]["value"] = 1 if int(value) != 0 else 0

    def _on_action(self, data: Dict[str, Any]):
        if data.get("action") == "calibrate_noise":
            self.calibrating_noise = True

    def _breath_loop(self):
        started = time.monotonic()
        last_state = 0
        last_report = 0.0
        while self.running:
            try:
                now = time.monotonic()
                phase = (now - started) % 5.0
                if phase < 2.2:
                    state, intensity = 1, int(round(70 * math.sin(math.pi * phase / 2.2)))
                else:
                    state, intensity = 0, 0

                self.properties["breath_state"]["value"] = state
                self.properties["breath_intensity"]["value"] = intensity

                state_changed = state != last_state
                if state_changed and self.properties["breath_action_en"]["value"]:
                    action = {1: "breath_start", 0: "breath_stop"}[state]
                    self._publish_message({"method": "action", "action": action})
                last_state = state

                delay_s = self.properties["report_delay_ms"]["value"] / 1000.0
                if state_changed or (now - last_report >= delay_s):
                    self._publish_message({
                        "method": "update",
                        "breath_state": state,
                        "breath_intensity": intensity,
                        "button0": self.properties["button0"]["value"],
                    })
                    last_report = now
                time.sleep(0.05)
            except Exception as e:
                self.logger.error(f"HX01 loop error: {e}")
                time.sleep(1)


class SK02Device(BaseVirtualDevice):
    """SK02 脉冲电磁锁设备。"""

    def __init__(self, device_id: str, **kwargs):
        super().__init__(device_id, "SK02", **kwargs)
        self.properties.update({
            "open": {"value": 1, "readable": True, "writeable": True},
            "button0": {"value": 0, "readable": True, "writeable": False},
            "button1": {"value": 0, "readable": True, "writeable": False},
            "lock_ttl": {"value": 0, "readable": True, "writeable": True},
            "game_guard": {"value": 0, "readable": True, "writeable": True},
        })
        self.properties["battery"]["value"] = 0
        self._last_pulse_ts = 0.0
        self._lock_deadline_ts = 0.0
        self._lock_last_ttl_s = 600
        self._guard_active = False
        self._ttl_lock = threading.Lock()
        self._ttl_thread = None

    def _device_init(self):
        self.logger.info("SK02 device initialized - unlocked (open=1)")
        self._ttl_thread = threading.Thread(target=self._lock_ttl_task, daemon=True)
        self._ttl_thread.start()

    def _lock_ttl_task(self):
        while self.running:
            time.sleep(0.25)
            self._check_deadline()

    def _release(self, source):
        self._guard_active = False
        self._lock_deadline_ts = 0.0
        self._lock_last_ttl_s = 600
        self.properties["open"]["value"] = 1
        self.properties["game_guard"]["value"] = 0
        self.properties["lock_ttl"]["value"] = 0
        self._trigger_unlock_pulse(source)

    def _check_deadline(self):
        with self._ttl_lock:
            if not self._lock_deadline_ts:
                return
            remain = self._lock_deadline_ts - time.monotonic()
            if remain > 0:
                self.properties["lock_ttl"]["value"] = math.ceil(remain)
                return
            self._release("ttl_expired")
        self._send_property_response("open", 0)
        self._send_property_response("lock_ttl", 0)

    def _trigger_unlock_pulse(self, source: str):
        now = time.monotonic()
        if now - self._last_pulse_ts < 3.0:
            self.logger.warning(f"SK02 unlock pulse rejected (source={source}): cooldown")
            return
        self._last_pulse_ts = now
        self.logger.info(f"SK02 unlock pulse 500ms (source={source})")

    def _on_property_changed(self, property_name: str, value: Any, msg_id: int):
        if property_name == "game_guard":
            with self._ttl_lock:
                now = time.monotonic()
                if value == 0 or (self._lock_deadline_ts and now >= self._lock_deadline_ts):
                    self._release("game_end")
                elif value == 1 and not self._guard_active and self._lock_deadline_ts:
                    self._release("existing_lease")
                elif (value == 1 and not self._guard_active) or (value == 2 and self._guard_active):
                    self._guard_active = True
                    self._lock_deadline_ts = now + 30
                    self.properties["lock_ttl"]["value"] = 30
                self.properties["game_guard"]["value"] = int(self._guard_active)
        elif property_name == "open":
            unlocked = 1 if value else 0
            with self._ttl_lock:
                if self._guard_active:
                    self.properties["open"]["value"] = 1
                    if unlocked:
                        self._release("set_open")
                    return
                self.properties["open"]["value"] = unlocked
                if unlocked:
                    self._lock_deadline_ts = 0.0
                    self._lock_last_ttl_s = 600
                    self.properties["lock_ttl"]["value"] = 0
                else:
                    ttl = self._lock_last_ttl_s if self._lock_last_ttl_s > 0 else 600
                    self._lock_deadline_ts = time.monotonic() + ttl
                    self.properties["lock_ttl"]["value"] = ttl
            if unlocked:
                self._trigger_unlock_pulse("set_open")
            else:
                self.logger.info(f"SK02 locked (open=0, lease={self.properties['lock_ttl']['value']}s)")
        elif property_name == "lock_ttl":
            with self._ttl_lock:
                if self._guard_active:
                    if value == 0:
                        self._release("ttl_zero")
                    else:
                        self.properties["lock_ttl"]["value"] = max(0, math.ceil(self._lock_deadline_ts - time.monotonic()))
                    return
            if isinstance(value, bool) or not isinstance(value, (int, float)):
                return
            if not math.isfinite(value) or value < 0 or value > 86400 or value != int(value):
                with self._ttl_lock:
                    if self.properties["open"]["value"] == 0 and self._lock_deadline_ts > 0:
                        remain = self._lock_deadline_ts - time.monotonic()
                        self.properties["lock_ttl"]["value"] = max(1, math.ceil(remain)) if remain > 0 else 0
                    else:
                        self.properties["lock_ttl"]["value"] = 0
                self.logger.warning(f"Ignoring invalid lock_ttl value: {value}")
                return
            ttl = int(value)
            unlocked_by_zero = False
            with self._ttl_lock:
                is_locked = (self.properties["open"]["value"] == 0)
                if ttl > 0:
                    self._lock_last_ttl_s = ttl
                    if is_locked:
                        self._lock_deadline_ts = time.monotonic() + ttl
                        self.properties["lock_ttl"]["value"] = ttl
                    else:
                        self._lock_deadline_ts = 0.0
                        self.properties["lock_ttl"]["value"] = 0
                else:
                    self._lock_deadline_ts = 0.0
                    self._lock_last_ttl_s = 600
                    self.properties["lock_ttl"]["value"] = 0
                    if is_locked:
                        self.properties["open"]["value"] = 1
                        unlocked_by_zero = True
            if unlocked_by_zero:
                self.logger.info("SK02 lock_ttl=0 while locked: open=1 (no pulse)")
                self._send_property_response("open", 0)
                self._send_property_response("lock_ttl", 0)

    def _on_action(self, data: Dict[str, Any]):
        if data.get("action") == "unlock":
            with self._ttl_lock:
                self._release("action_unlock")


if __name__ == "__main__":
    # 测试代码
    devices = []
    
    try:
        # 创建各种设备实例
        td01 = TD01Device("td01001aabbc")
        dianji = DianjiDevice("dianji001aab")
        zidongsuo = ZidongsuoDevice("zidongsuo001")
        qtz = QTZDevice("qtz001aabbcc")
        pj01 = PJ01Device("pj01001aabbcc")
        qiya = QiyaDevice("qiya001aabbcc")

        devices = [td01, dianji, zidongsuo, qtz, pj01, qiya]
        
        # 启动所有设备
        for device in devices:
            device.start()
            time.sleep(1)  # 错开启动时间
        
        print("All virtual devices started. Press Ctrl+C to stop.")
        
        # 保持运行
        while True:
            time.sleep(1)
            
    except KeyboardInterrupt:
        print("\nStopping all devices...")
        for device in devices:
            device.stop()
        print("All devices stopped.")
