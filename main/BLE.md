# OpenMic BLE standby protocol

BLE provides status/control and automatic recording transfer while idle.
WiFi HTTP remains available for AP and shared-LAN access.

The AP transfer build accepts `AP_ON` / `AP_OFF`. `AP_ON` starts the open
`OpenMic-xxxx` transfer hotspot at `192.168.4.1`, using the existing port 80
`/files` service. Status adds `ap:1` while the transfer AP runs and reports its
address in `wifi`/FFF2. `record:OFF` plus `record_seg:0` means the recording file
has closed and the app can refresh. The phone must join the hotspot separately.

## Service

Custom 16-bit UUIDs:

| UUID | Attribute | Access | Meaning |
|------|-----------|--------|---------|
| `FFF0` | Service | - | OpenMic standby service |
| `FFF1` | Status | read + notify | JSON status string |
| `FFF2` | WiFi IP | read + notify | IPv4 address, empty when offline |
| `FFF3` | Command | read + write | `WIFI_SET:<ssid>,<password>` / `WIFI_ON` / `WIFI_OFF` |
| `FFF5` | File transfer | read + write | Idle file listing and resumable chunks; protocol below |

Android represents these as
`0000fff0-0000-1000-8000-00805f9b34fb` and so on.

Status JSON:

```json
{"record":"OFF","sdcard":"MOUNTED","wifi":"192.168.1.50","battery_mv":4100}
```

- `record`: `ON` or `OFF`
- `sdcard`: `NONE`, `MOUNTED` or `UNMOUNTED`
- `wifi`: IPv4 address, empty while the link is down
- `battery_mv`: battery voltage in millivolts

The phone writes `WIFI_ON` before transferring. The main OpenMic loop applies
the request and, once an IP address appears, notifies the phone which then
switches to `http://<ip>/files`.

WiFi provisioning is separate from connection control:

1. `WIFI_SET:<ssid>,<password>` saves the credentials without rebooting or
   changing the current WiFi connection or saved on/off preference.
2. `WIFI_ON` enables WiFi using the saved credentials. If credentials changed
   while WiFi was already running, this request reloads the WiFi configuration.
3. `WIFI_OFF` disables WiFi and retains the credentials for the next connection.

SSID is 1–32 UTF-8 bytes and cannot contain a comma. The password is 0–63
UTF-8 bytes; an empty password selects an open network and commas are allowed
in the password. Neither field supports NUL. The ATT write response acknowledges
receipt; credentials are saved by the application loop, and connection success
is indicated by the reported IP address. It does not verify the password.

Internal settings writes must use flat names (`wifissid`, `wifipass`,
`wifistart`). A nested `wifi` object resets omitted settings and can schedule a
restart. Keep SSID/password marked `.live` in RevK and regenerate settings after
applying the component patch. Host regression: `python tools/test_wifi_settings.py`.
# 空闲录音文件传输（FFF5）

FFF5 为 READ / WRITE 特征，追加在已有特征之后。APP 写请求，收到写确认后读取响应；状态 6 表示等待 SD 任务处理，稍后重复读取，不重复写入。响应保留到下一个请求，支持 ATT 长读及较小 MTU。一次仅允许一个请求在途。

请求：`op:u8, id:u16LE, offset:u32LE, filename:ASCII`，总长 7–87 字节。op=1 按文件名字典顺序列举下一个 WAV，filename 是上一个文件名，首次为空；op=2 从 offset 读取 filename。

响应：`status:u8, id:u16LE, offset:u32LE, total:u32LE, crc32:u32LE, payload`。最多 495 字节，payload 最多 480 字节。status=0 成功，1 列表结束，2 录音/保存中，3 SD 未挂载，4 读取失败，5 参数无效，6 处理中（仅前三字节）。CRC32 为 payload 的标准 IEEE CRC32。列表 payload 是文件名，total 是文件总字节数；读取 payload 是 WAV 原始字节。

文件操作由 `sd_task` 在完成当前录音写入及关闭处理后执行。每次检查录音开关、MIC_RECORD、打开的 SD 文件及段号；不保留跨请求文件句柄。正在录音时返回 busy，手机保留临时文件并在空闲后续传。不会删除 SD 原文件。
