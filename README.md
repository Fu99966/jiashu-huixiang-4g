# 家书回响｜4G 长者无屏陪伴盒

![家书回响封面：短信写成家里能听见的声音](docs/cover.jpg)

本包包含 STM32 固件源码、固定版本的构建脚本、本地网页管理台及已刷写验证的应用区固件 HEX。原型使用 STM32 NUCLEO-F413ZH、移远 QADP-EC200U-Arduino 4G 扩展板与套件扬声器。

## 目录

- `elder-box-dualboard.ino`、`src/`：Arduino sketch、拨号状态机、短信家书与播放、外设与配置存储。
- `build-target.sh`：STM32 目标固件编译脚本。
- `web/`：Python 本地服务、HTML 页面、串口依赖以及用于 Mac 的 EC200U USB AT 适配器。
- `firmware/`：和本源码版本对应的应用区 HEX 及 SHA-256 校验清单，不含联系人配置或设备读回镜像。

## 编译与烧录

1. 使用 Arduino CLI 1.4.1 并安装 STM32duino 2.11.0（板卡核心 `STMicroelectronics:stm32`）。安装索引：`https://github.com/stm32duino/BoardManagerFiles/raw/main/package_stmicroelectronics_index.json`。
2. 保留解压后的 `elder-box-dualboard` 目录名，让它与 .ino 文件名一致。运行 `sh ./build-target.sh` 编译；脚本会为固件设置 4096 字节的串口 RX 缓冲。
3. 用白板板载 ST-LINK 烧录应用区 HEX。已有联系人时先备份配置；只擦写固件所在的应用扇区，不要全片擦除，联系人配置在 Sector 15（`0x08160000`）。

## 本地管理台

安装依赖：`python3 -m pip install -r web/requirements.txt`。白板 USB 串口通过环境变量 `ELDER_MCU_PORT` 指定；黑板 USB AT 若已被系统识别为串口，则用 `ELDER_AT_PORT` 指定。运行 `python3 web/server.py` 后，本机浏览器打开 `http://127.0.0.1:8080/`。Windows 需将默认示例 COM 号换成自己的设备端口。

macOS 若识别到 EC200U 但没有生成串口，可设置 `ELDER_AT_PORT=usb:2c7c:0901`，并让 `ELDER_LIBUSB` 指向本机可信安装的 libusb 动态库。本包不附带第三方驱动或动态库。管理台默认只监听本机地址，不建议把其管理接口暴露到公网。

## 复现状态

已验证目标固件编译、ST-LINK 烧录与配置区保留、4G 驻网及网络校时、本地网页以及网页下发 TTS 指令。修复版去掉了家书短信的夜间静默限制，保留定时提醒和自动外呼的原规则。普通短信家书、播毕回执和未接通后的提醒，仍需用真实测试号码完成端到端验收。设备不是紧急呼救或医疗设备。

本仓库不含联系人、日志、卡号、设备配置、历史文件或备份。仓库尚未声明开源许可证。
