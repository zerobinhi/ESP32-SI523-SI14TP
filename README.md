# ESP32-SI523-SI14TP

基于 **ESP32-C6 (ESP-IDF 6.1)** 的智能门锁控制系统，集成触摸密码按键、NFC 刷卡、指纹识别、OLED 状态显示、电池电压监测、低功耗浅睡眠唤醒以及 Wi-Fi SoftAP + Captive Portal Web 管理后台。

## 核心硬件与引脚配置

详见 [app_config.h](main/src/app_config.h)：

| 模块 | 型号/接口 | 引脚配置 | 说明 |
| :--- | :--- | :--- | :--- |
| 触摸键盘 | SI14TP (I2C `0x68`) | `SCL=GPIO7`, `SDA=GPIO6`, `IIC_EN=GPIO21`, `RST=GPIO19`, `INT=GPIO3` | 6 位数字密码开锁 (`*` 清空，`#` 确认) |
| NFC 读卡 | SI523 (I2C `0x28`) | `SCL=GPIO7`, `SDA=GPIO6`, `RST=GPIO10`, `INT=GPIO0` | ACD 低功耗检卡，支持 ISO14443A 4/7/10 字节 UID，最多 20 张卡 |
| 指纹模块 | ZW111 (UART1 `115200`) | `TX=GPIO22`, `RX=GPIO23`, `CTL=GPIO20`, `INT=GPIO2` | 自动录入/比对/删除，最多 100 枚指纹 |
| 显示屏 | OLED (I2C `0x3C`) | `SCL=GPIO7`, `SDA=GPIO6` | 128×64 状态与电量图标显示 |
| 电池监测 | ADC1 Channel 1 | 分压电阻 `470kΩ / 470kΩ` | 周期采样电池电压并刷新 OLED 电量图标 |
| 蜂鸣器与锁控 | GPIO 输出 | `BUZZER=GPIO18`, `LOCK_LED=GPIO11` (低有效) | 成功/失败提示音与开锁驱动 |

## 目录结构

- `main/`：主入口、共享硬件总线管理 (`app_hw`)、SPIFFS 加载、Wi-Fi SoftAP、DNS 劫持、HTTP/WebSocket 服务
- `components/`：独立驱动与功能组件 (`battery`, `buzzer`, `nvs`, `oled`, `si14tp`, `si523`, `sleep`, `zw111`)
- `data/`：烧录至 `spiffs` 分区的静态前端页面 (`index.html`, `style.css`, `favicon.ico`)

## 编译与烧录

```bash
idf.py set-target esp32c6
idf.py build
idf.py flash monitor
```

默认热点名称为 `ESP32SmartLock`，默认 Wi-Fi 密码为 `12345678`，默认门锁密码为 `123456`。连接热点后通过 Captive Portal 或访问 `http://192.168.4.1/` 即可管理卡片、指纹和系统设置。
