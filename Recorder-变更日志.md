
## 2026-11-20 · 四层板首板测试入口

先改 GPIO40 试排固件并同步主固件 main/OpenMic.c、ble.c 和 board_test.h。增加 TF 临时文件读写比对、开机双麦 RMS 查询、BLE 回读和 USB 串口随机标记。挂载失败仅在明确请求格式化时允许普通 SD 挂载流程格式化。main/BLE.md 和 tools/recorder_board_test.py 提供首板操作。验证脚本语法及固件副本一致性，未编译或上板；须刷入新固件并执行实测。

## 2026-11-23 · Recorder 纯 BLE 控制与空闲同步

先修改试排 Firmware，再同步主固件 main/OpenMic.c、ble.c、ble.h、BLE.md、sdkconfig 和 sdkconfig.defaults。取消应用层配网、热点、网页、HTTP 上传和 SIP 注册。保留 RevK 板级初始化与编译依赖，启动流程绕过网络服务。侧键与 FFF3 共用录音状态，FFF5 在卡挂载且录音关闭后提供目录和分块读取；保留四层板硬件诊断。

同步修改工作区 AudioAPP 的蓝牙客户端、状态界面、协议测试、权限和说明。录音上传至手机私有目录，重新连接支持续传，成品支持离线播放。Android 调试包构建成功，3 项协议测试通过。ESP32 相关源文件通过目标工具链语法检查，试排与主固件上述文件逐字节一致。本次没有编译或烧录固件；双端交叉控制、断线续传、实际速率和整文件一致性待首板联调。

## 2026-11-23 · BLE 遥控录音首板诊断

先修改试排 Firmware/main/OpenMic.c 并同步主固件。侧键停止录音改为检测新按下事件，避免开机时持续按下的输入反复取消 BLE 启动。串口回报 BLE 录音命令处理后的录音和挂载状态。AudioAPP 源码增加 GATT 连接、服务发现、录音命令与状态变化日志，界面提示未连接或卡未挂载。两份固件文件哈希一致。本次未构建或烧录固件，Android 构建及进一步手机日志读取未获授权，端到端结果待验证。

## 2026-11-24 根工程构建路径修复

修改原工程的 build_project.bat、set_target.bat 和 .vscode/settings.json，使构建入口使用本机 ESP-IDF v5.5.4、对应 Python 环境和当前工作区的编译数据库。旧 build 保留为 build.before-path-fix-20261124212240。验证本机 CMake 3.30.2 可运行，ESP-IDF Python 依赖检查通过。运行 build_project.bat 时 Windows 启动 Xtensa GCC 报 WinError 623（无效的系统 DLL 重定位），单独执行编译器 --version 同样失败。本次未生成新的 build.ninja 或固件，日志位于 build-path-check.log。

## 2026-11-24 TF 卡启动引脚诊断和旧 CMD 迁移

修改试排 Firmware/main/OpenMic.c，并同步到根工程 main/OpenMic.c 原文件。RevK 加载设置后、BLE 和 SDMMC 初始化前，输出 TF 的 CMD、CLK、DAT0–3 和 CD。仅在 CMD 已启用且为 GPIO14 时将引脚号改为 40，保留 GPIO 标志并写入 NVS 的 sdcmd 键。提交失败会打印错误，本次启动使用 GPIO40。已静态核对两处实现、设置键和启动顺序。工具链启动报 Windows DLL 重定位错误，未完成编译、刷写或实板挂载验证。

## 2026-11-24 主 App 长按远程关机

在 Recorder 试排 Firmware/main 和根工程 main 的原文件 ble.c、ble.h、OpenMic.c 中加入 POWER_OFF 蓝牙命令，主循环先停止录音，等待 WAV 文件关闭，再进入现有卸载和关机流程。手机端修改位于 E:\Vibe_Coding\Project\AudioAPP，首页录音键保留短按开始/停止，长按发送关机。Android 离线 assembleDebug 和 testDebugUnitTest 成功。Xtensa GCC 启动时仍报系统 DLL 重定位错误，未生成或刷写固件，尚未验证实机关机。

## 2026-11-24 录音时间、按键状态和手机文件同步

修改试排固件 Firmware/main 与根工程 main 的 OpenMic.c、ble.c 原文件：手机校时和录音请求的处理顺序、同次启动且跨校时的在录 WAV 修改时间、录音状态切换时的优先通知和重试。配套主 App 位于 E:\Vibe_Coding\Project\AudioAPP，串行初始化蓝牙状态订阅与校时、补读状态，录音结束后刷新文件，兼容 Recorder FFF5 索引协议及手机 WAV 导出。主 App 调试 APK、单元测试、Android 仪器测试包均构建成功，13 项文件协议单测通过。ADB 没有连接手机；固件完整构建仍受 Xtensa GCC 的 WinError 623 阻塞，未刷机或实测。断电前已关闭且无可信时间的历史录音未作时间推断。

## 2026-11-24 实体长按关机蓝牙断开

在试排固件 Firmware/main 及根工程 main 的 OpenMic.c、ble.c、ble.h 原文件中调整长按和关机顺序：结束录音写入，在等待 USB 拔出前停止蓝牙广播并断开连接。主 App 增加基于设备有效回复的失联超时处理。Android Debug 构建和单元测试通过；已验证 App 超时逻辑、两份固件修改一致，完成部分 ESP Clang 语法检查。Xtensa GCC 因 Windows 错误 623 无法启动，未生成或刷入固件，尚未实机测试。

## 2026-11-25 蓝牙文件读取提速
在试排及根工程 main/OpenMic.c 和 main/ble.c 原文件中加入 4 KiB 顺序预读、切换文件/录音/卸载时清空缓存，并在连接时请求 251 字节链路层数据包。保留原 FFF5 格式及偏移续传。已对照两份源码、用模型验证顺序及随机偏移读取。运行 build_project.bat 时 ESP-IDF 环境激活失败，未生成新固件，实际传输速度及功耗待实测。

## 2026-11-26 启用按需 AP 直连下载

先修改试排 Firmware/main，再同步到根工程 main。两个目录均修改 OpenMic.c、ble.c、ble.h、CMakeLists.txt 原文件，并新增 recorder_ap.c、recorder_ap.h。主 APP 通过蓝牙 AP_ON、AP_OFF 控制 OpenMic-XXXX 热点，设备就绪后上报 AP 状态和 192.168.4.1。HTTP 提供只读 WAV 列表和支持 Range 的下载。热点默认关闭。两处源码一致，ESP-IDF 5.5.4 完整构建、签名和分区大小检查通过，生成 build/OpenMic.bin，剩余分区容量 33%。未烧录，手机连接、实际传输速度和断点续传待实机验证。

## 2026-11-28 仅实体按键长按关机

试排 Firmware/main 与根工程 main 的 OpenMic.c、ble.c、ble.h 原文件同步修改。移除空闲计时、蓝牙 POWER_OFF 和框架重启请求进入正常关机流程的入口，沿用实体按键长按及录音收尾逻辑。ESP-IDF 5.5.4 构建、签名、分区检查通过，生成 build/OpenMic.bin。尚未烧录实测。
