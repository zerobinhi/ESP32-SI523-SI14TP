# ESP32-SI523-SI14TP

基于 **ESP32-C6 (ESP-IDF 6.1.0)** 的智能门锁控制系统，集成触摸密码按键、NFC 刷卡、指纹识别、OLED 状态显示、电池电压监测、低功耗浅睡眠唤醒以及 Wi-Fi SoftAP + Captive Portal Web 管理后台。

## 核心硬件与引脚配置

详见 [lock_config.h](components/hal/bsp_board/include/lock_config.h) 与 [Kconfig](components/hal/bsp_board/Kconfig)：

| 模块 | 型号/接口 | 引脚配置 | 说明 |
| :--- | :--- | :--- | :--- |
| 触摸键盘 | SI14TP (I2C `0x68`) | `SCL=GPIO7`, `SDA=GPIO6`, `IIC_EN=GPIO21`, `RST=GPIO19`, `INT=GPIO3` | 6 位数字密码开锁 (`*` 清空、连按 3 次 `*` 手动休眠，`#` 确认) |
| NFC 读卡 | SI523 (I2C `0x28`) | `SCL=GPIO7`, `SDA=GPIO6`, `RST=GPIO10`, `INT=GPIO0` | ACD 低功耗检卡，支持 ISO14443A 4/7/10 字节 UID，默认最多 32 张卡（Kconfig 可配 1–64） |
| 指纹模块 | ZW111 (UART1 `115200` / 回退 `57600`) | `ESP32 TX=GPIO23`, `ESP32 RX=GPIO22`, `CTL=GPIO20`, `INT=GPIO2` | 自动录入/比对/删除，最多 100 枚指纹；断电休眠时 UART 引脚切为高阻态防止倒灌漏电 |
| 显示屏 | OLED (I2C `0x3C`) | `SCL=GPIO7`, `SDA=GPIO6` | 128×64 SSD1306 状态、中文提示与电量图标显示 |
| 电池监测 | ADC1 Channel 1 (`GPIO1`) | 分压电阻 `470kΩ / 470kΩ` | 周期采样电池电压（支持未校准线性回退与迟滞消抖） |
| 蜂鸣器与锁控 | GPIO 输出 | `BUZZER=GPIO18`, `LOCK_ACTUATOR=GPIO11` (低有效) | 成功/失败提示音与开锁驱动（默认保持 1000 ms 自动回锁） |

## 目录结构

- `main/`：系统入口 (`main.c`)、SPIFFS 资源挂载 (`net_spiffs`)、Wi-Fi SoftAP (`net_wifi`)、Captive Portal DNS (`net_dns`)、HTTP/WebSocket 门户 (`net_web_portal`)
- `components/hal/bsp_board/`：共享 I2C 总线、GPIO 极性抽象与睡眠保持、统一配置层 (`lock_config.h` / `Kconfig`)
- `components/services/`：`svc_storage` (NVS KV/Blob 封装)、`svc_power` (空闲超时 Light Sleep 与多参与者唤醒协调)
- `components/drivers/`：底层外设驱动 (`drv_si14tp`, `drv_si523`, `drv_zw111`, `drv_oled`, `drv_lock`, `drv_buzzer`, `drv_battery`)
- `components/app/`：应用层业务编排 (`app_lock_mgr`)、本地凭据管理 (`app_credentials`)、OLED UI 引擎 (`app_ui`)
- `data/`：烧录至 `spiffs` 分区的静态前端页面 (`index.html`, `style.css`, `favicon.ico`)

## 编译与烧录

```bash
idf.py set-target esp32c6
idf.py menuconfig   # 确认 Flash 大小 (4MB vs 16MB)、PM_ENABLE 及 Smart Lock 参数
idf.py build
idf.py flash monitor
```

默认热点名称为 `ESP32SmartLock`，默认 Wi-Fi 密码为 `12345678`，默认门锁密码为 `123456`（首次部署请及时修改）。连接热点后通过 Captive Portal 或访问 `http://192.168.4.1/` 即可直接管理卡片、指纹、远程开锁与系统设置；无人连接且空闲超过设定时间后设备会进入 Light Sleep（默认挂起 SoftAP 射频并在任意按键/刷卡/指纹唤醒时恢复）。
