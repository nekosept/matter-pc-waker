# matter-pc-waker

基于 **Seeed Studio XIAO ESP32S3** + **ESP-IDF v5.5** + **`espressif/esp_matter`** + **`espressif/esp_tinyusb`** 的 **Apple Home (Matter) 远程 USB 电脑唤醒 & 一键睡眠控制器**。

无需拆机、无需接主板 `PWR_SW` 跳线、无需在电脑上安装任何常驻软件或驱动——只需将 XIAO ESP32S3 插在电脑 USB 口上，在 iPhone「家庭」App 里即可一键让电脑进入 **S3 睡眠**，或通过标准 **USB Remote Wakeup** 唤醒睡眠中的 Windows PC。

## 特性与安全设计

- **双 Matter 开关端点（瞬时按钮语义）**：
  - **Endpoint 1（唤醒开关）**：以 USB HID 键盘枚举（配置描述符声明 `TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP`），点击“打开”时仅调用 `tud_remote_wakeup()` 发送 USB Resume 信号唤醒睡眠中的主机，0.5 秒后自动复位为“关闭”。
  - **Endpoint 2（睡眠开关）**：通过 USB HID **Generic Desktop (`0x01`) → System Control (`0x80`) → System Sleep (`0x82`)**（`TUD_HID_REPORT_DESC_SYSTEM_CONTROL`）发送标准系统睡眠信号，触发后 0.5 秒自动复位为“关闭”。
- **零 BadUSB 风险**：代码仅支持协议层 Remote Wakeup 与标准 System Sleep (`0x82`)，从未调用任何键盘按键打字报告。
- **无硬编码 Wi-Fi 密码**：走标准 Matter BLE 配网流程，由 Apple Home 安全下发 Wi-Fi 凭据。
- **长期在线稳定性优化**：
  - 使用 ESP-IDF 原生 `espressif/mdns`（`CONFIG_USE_MINIMAL_MDNS=n`），避免极简 mDNS 在 Apple Home 下的重连丢包；
  - USB 供电下禁用 Wi-Fi Modem Sleep（`esp_wifi_set_ps(WIFI_PS_NONE)`）与 ESP32 Light Sleep（`CONFIG_PM_ENABLE=n`），确保不错过 IPv6/mDNS 组播与 USB 挂起/重新枚举。

## 硬件要求

- **Seeed Studio XIAO ESP32S3**（普通版，需接好随附 2.4GHz IPEX 外置天线）
- 一根支持数据传输的 USB-C 线，直连电脑主板 USB 口（S3 睡眠下需保持 5VSB 供电）
- 局域网内需有在线的 **Apple 家庭中枢**（HomePod / HomePod mini / Apple TV）以支持 Matter 接入与外网 5G 远程控制

## 工程结构

```text
matter-pc-waker/
├── CMakeLists.txt
├── partitions.csv          # 8MB Flash 自定义分区表（ota_0/ota_1 各 3MB）
├── sdkconfig.defaults      # TinyUSB 纯 HID + NimBLE + 原生 mDNS 配置
├── matter-pairing-qr.png   # Matter 默认测试配对二维码
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml   # espressif/esp_tinyusb + espressif/esp_matter
    └── app_main.cpp        # USB HID Remote Wakeup + System Sleep + Matter 双开关端点
```

## 编译与烧录

需安装 **ESP-IDF v5.5.x**（Windows 原生 PowerShell 可直接编译，无需 WSL2）：

```powershell
git clone https://github.com/nekosept/matter-pc-waker.git
cd matter-pc-waker

# 加载 ESP-IDF 环境后编译烧录
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash
```

> **提示（如何再次进入下载模式）**：刷入本固件后，原生 USB-C 口会切换为纯 HID 键盘，COM 口会隐藏。后续如需重刷固件，请按住板载 **`B` (BOOT)** 键不放，短按一下 **`R` (RESET)** 键（或按住 BOOT 重插 USB-C）再松开，即可重新出现 COM 口；刷完后短按一次 `R` (RESET) 键退出下载模式。

## 板载按键与指示灯 (LED, GPIO21)

- **短按 `B` (BOOT) 键**：手动触发一次 USB Remote Wakeup 唤醒（与 Apple Home 点击开关效果完全相同）。
- **长按 `B` (BOOT) 键 ≥ 5 秒**：恢复 Matter 出厂设置（LED 快闪 6 次后重启并清除旧配网）。

| 状态 | 橙色 LED 行为 | 含义 |
| --- | --- | --- |
| Matter 配对模式 | 每 1.6 秒**双闪** | 等待 iPhone 家庭 App 扫码配网 |
| 已配网，USB 未挂载 | 每 0.4 秒快闪 | 尚未完成主机 USB 枚举 |
| 正常运行（开机态） | 每 2 秒短闪 1 次 | 已配网且 USB HID 正常枚举 |
| 主机 S3 睡眠且已授权 | 每 4 秒极短闪 1 次 | 已就绪，可随时远程唤醒 |
| 触发唤醒 | 快闪 3 次 | 已发送 `tud_remote_wakeup()` USB Resume 信号 |

## Apple 家庭 App 配对步骤

- **配对二维码**：![Matter Pairing QR](./matter-pairing-qr.png)
- **QR Payload**：`MT:Y.K9042C00KA0648G00`
- **手动配对码**：`3497-011-2332`（测试 DAC，Discriminator `3840` / Passcode `20202021`）

1. 首次配对前，请先将 iPhone 临时连接到 **2.4GHz Wi-Fi**，并**暂时关闭手机上的 VPN / 代理软件**（避免干扰局域网 IPv6/mDNS 发现）。
2. 确认板载橙色 LED 正在双闪（若超过 15 分钟未配对，短按 `R` 键重开配对窗口）。
3. 打开 iPhone **家庭** App → 点击右上角 **`+`** → **添加配件** → 扫描二维码或输入手动配对码 `3497-011-2332`。
4. 提示 **“未认证的配件”** 时点击 **“仍然添加”**（自制固件使用测试 DAC，属正常现象）。
5. 添加完成后，Apple Home 默认会把两个开关合并在一个配件卡片里：**点开或长按配件 → 右下角设置 → 点击「显示为单独的磁贴」**，即可拆成“唤醒电脑”与“电脑睡眠”两个独立开关。
6. 配对完成后，即可将 iPhone 切回 **5GHz Wi-Fi** 或 **5G 移动流量**远程睡眠 / 唤醒电脑。

## 常见问题排查

- **Windows 睡眠唤醒失败**：
  - `powercfg /a` 确认系统支持 `待机 (S3)`；
  - `powercfg /devicequery wake_armed` 确认 `HID Keyboard Device`（`VID_303A&PID_4005`）在唤醒列表；
  - 直连主板后置原生 USB 口，BIOS 中关闭 **ErP Ready**、开启 **Wake on USB / USB S3 Wake**。
- **配对提示“无法接入网络”**：
  - 确认配对时 iPhone 连的是 **2.4GHz Wi-Fi** 且**已关闭 VPN/代理**；
  - 确认 HomePod / Apple TV 在线且与路由器未开启 AP 隔离，必要时重启当前主家庭中枢或路由器后重试。

## License

[MIT](./LICENSE)
