# ESP32-P4 GoPro BLE/Wi-Fi → Local RTMP → RTSP/TCP + Sensors + Web Dashboard

## 🇬🇧 English

This project uses a **Waveshare ESP32-P4-Module-DEV-KIT** to automatically control an **OpenGoPro-compatible GoPro** over BLE, create a Wi-Fi Access Point for the camera, receive the camera's RTMP stream directly on the ESP32-P4, extract the H.264 video and expose it as an **RTSP/TCP** stream that can be opened on a PC with **VLC**.

The same firmware also manages:

- the board's integrated RJ45 Ethernet interface;
- Wi-Fi and BLE through the ESP32-C6 and ESP-Hosted;
- AHT20 and BMP280 I2C sensors;
- a web monitoring dashboard;
- `/status` and `/sensors` HTTP endpoints;
- OTA firmware update through `/update`;
- automatic GoPro live recovery after reset or network loss;
- low-power infrastructure, although the current configuration runs continuously.

The configuration documented here uses the **720p profile**, which currently provides the best visual result and stability for this project.

---

## 🧠 General Architecture

```text
                         CONTROL
GoPro  <------------------------------------  ESP32-P4
        BLE / OpenGoPro                       │
                                              │ Wi-Fi AP through ESP32-C6
                                              │ SSID: GoPro-AP_test
                                              │ AP IP: 192.168.4.1
                                              ▼
GoPro Wi-Fi: 192.168.4.2
        │
        │ RTMP/TCP
        │ rtmp://192.168.4.1:1935/live/test
        ▼
ESP32-P4
Local RTMP server
        │
        │ AVC / H.264 extraction
        │ AVCC → Annex-B
        ▼
H.264 bridge
        │
        ▼
RTSP/TCP server
rtsp://192.168.1.3:8554/stream
        │
        │ RJ45 Ethernet
        ▼
PC
VLC / FFmpeg / ffplay
```

Summary:

```text
BLE       = GoPro control
Wi-Fi AP  = GoPro → ESP32-P4 connection
RTMP      = GoPro video input → ESP32-P4
H.264     = video forwarded without decoding/re-encoding on the ESP32
RTSP/TCP  = ESP32-P4 video output → PC
Ethernet  = local PC ↔ ESP32-P4 link
HTTP      = sensor dashboard + status + OTA
```

The video stream **does not travel over BLE**.

---

## ✅ Current Project State

- ESP32-P4 working;
- ESP32-C6 working through ESP-Hosted;
- `GoPro-AP_test` Wi-Fi AP working;
- OpenGoPro BLE control working;
- automatic GoPro Wi-Fi connection;
- local RTMP server on the ESP32-P4;
- H.264 video reception;
- RTMP → H.264 Annex-B → RTSP bridge;
- RTSP over TCP;
- VLC playback over Ethernet;
- integrated IP101GRI RJ45 Ethernet;
- static Ethernet address `192.168.1.3`;
- AHT20 + BMP280 sensors working;
- web sensor dashboard working;
- HTTP OTA;
- 32 MB PSRAM available;
- recommended video profile: **720p / 30 fps**.

---

## 📁 Project Structure

```text
project/
│
├── main/
│   ├── CMakeLists.txt
│   ├── eth_hello_main.c
│   ├── gopro_ble.c
│   ├── gopro_ble.h
│   ├── idf_component.yml
│   ├── rtmp_ingest.c
│   ├── rtmp_ingest.h
│   ├── rtsp_bridge.cpp
│   └── rtsp_bridge.h
│
├── managed_components/
├── .gitignore
├── CMakeLists.txt
├── dependencies.lock
├── partitions_ota.csv
├── readme.md
└── sdkconfig
```

### Main file roles

**`eth_hello_main.c`**: global startup, Ethernet, static IP, Wi-Fi AP, network events, RTMP server, RTSP server, sensors, HTTP, OTA, low-power logic and GoPro manager.

**`gopro_ble.c`**: NimBLE, GoPro scan, pairing, GATT discovery, Wi-Fi connection, `SetLivestreamMode`, `GetLivestreamStatus`, `SetCameraControl`, `SetShutter` and recovery after network loss.

**`rtmp_ingest.c`**: local RTMP TCP server on port `1935`, RTMP handshake, AMF commands, AVC reception, SPS/PPS extraction, AVCC → Annex-B conversion and H.264 Access Unit forwarding.

**`rtsp_bridge.cpp`**: RTSP server based on `esp_media_protocols`, port `8554`, H.264, TCP transport.

---

# 🌐 Networking

## ESP32-P4 Ethernet

```text
ESP32-P4 Ethernet : 192.168.1.3
Netmask            : 255.255.255.0
Gateway            : 0.0.0.0
```

In `eth_hello_main.c`:

```c
static void set_static_ip(void)
{
    ESP_ERROR_CHECK(esp_netif_dhcpc_stop(s_eth_netif));
    esp_netif_ip_info_t ip = {0};
    ip.ip.addr      = ESP_IP4TOADDR(192, 168, 1, 3);
    ip.gw.addr      = ESP_IP4TOADDR(0, 0, 0, 0);
    ip.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_eth_netif, &ip));
}
```

## PC Ethernet

Tested configuration:

```text
PC Ethernet : 192.168.1.2
Netmask      : 255.255.255.0
Gateway      : empty
```

Tests:

```powershell
ping 192.168.1.3
Test-NetConnection 192.168.1.3 -Port 8554
```

Expected result:

```text
TcpTestSucceeded : True
```

> If the PC Wi-Fi interface also uses `192.168.1.0/24`, Windows may select the wrong route. Check the routing table or move the dedicated Ethernet link to another subnet.

## Wi-Fi Access Point

```text
SSID       : GoPro-AP_test
Password   : GoPro123
Channel    : 11
AP IP      : 192.168.4.1
Netmask    : 255.255.255.0
AP Gateway : 192.168.4.1
```

Wi-Fi/BLE stack:

```text
ESP32-C6
ESP-Hosted
esp_wifi_remote
SDIO
```

## GoPro

Observed DHCP address:

```text
192.168.4.2
```

The HTTP recovery path also targets:

```text
http://192.168.4.2:8080
```

## Local RTMP

The GoPro publishes directly to:

```text
rtmp://192.168.4.1:1935/live/test
```

```c
#define GOPRO_RTMP_URL "rtmp://192.168.4.1:1935/live/test"
#define LOCAL_RTMP_PORT 1935
```

The PC is **no longer the RTMP server**. The RTMP server runs on the ESP32-P4.

## RTSP

VLC URL:

```text
rtsp://192.168.1.3:8554/stream
```

Transport:

```text
RTSP/TCP
RTP interleaved over RTSP TCP
```

---

## 📌 Address Summary

| Element | Address / value | Role |
|---|---|---|
| PC Ethernet | `192.168.1.2` | RTSP client |
| ESP32-P4 Ethernet | `192.168.1.3` | HTTP + RTSP |
| Ethernet netmask | `255.255.255.0` | Local subnet |
| Ethernet gateway | `0.0.0.0` | No local gateway |
| RTSP | `rtsp://192.168.1.3:8554/stream` | Video output |
| RTSP port | `8554` | RTSP server |
| ESP32 Wi-Fi AP | `192.168.4.1` | GoPro network |
| GoPro Wi-Fi | typically `192.168.4.2` | DHCP client |
| SSID | `GoPro-AP_test` | ESP32 AP |
| Password | `GoPro123` | WPA2-PSK |
| RTMP | `rtmp://192.168.4.1:1935/live/test` | GoPro target |
| RTMP port | `1935` | Local RTMP server |
| Dashboard | `http://192.168.1.3/` | Web interface |
| AHT20 | `0x38` | Temperature + humidity |
| BMP280 | `0x77` | Temperature + pressure |

---

# 🔁 Automatic GoPro Sequence

```text
1. ESP32-P4 boot
2. Ethernet initialization
3. ESP32-C6 / ESP-Hosted startup
4. Wi-Fi AP creation
5. Local RTMP server startup
6. Sensor initialization
7. NimBLE initialization
8. Wait for Ethernet link
9. RTSP server startup
10. HTTP server startup
11. GoPro BLE scan
12. BLE connection
13. Pairing / security
14. GATT discovery
15. PairingFinish
16. ThirdPartyClientInfo
17. GoPro Wi-Fi scan
18. Detect GoPro-AP_test
19. RequestConnectNew
20. GoPro joins ESP32 Wi-Fi
21. Wi-Fi stability wait
22. SetLivestreamMode
23. Poll GetLivestreamStatus
24. READY
25. SetCameraControl EXTERNAL
26. SetShutter ON
27. GoPro connects to RTMP server
28. RTMP publication
29. SPS/PPS + H.264 reception
30. LivestreamStatus state=3 STREAMING
31. VLC receives RTSP/TCP video
```

The first startup may take several tens of seconds.

---

# 🎥 Video

## Reference profile: 720p

```text
Resolution : 720p
FPS        : 30
Minimum    : 2500 kb/s
Start      : 4000 kb/s
Maximum    : 6000 kb/s
Lens       : Wide
```

Payload:

```c
/* 720p */
payload[pos++] = 0x18;
payload[pos++] = 0x07;

/* minimum 2500 kb/s */
payload[pos++] = 0x38;
payload[pos++] = 0xC4;
payload[pos++] = 0x13;

/* maximum 6000 kb/s */
payload[pos++] = 0x40;
payload[pos++] = 0xF0;
payload[pos++] = 0x2E;

/* start 4000 kb/s */
payload[pos++] = 0x48;
payload[pos++] = 0xA0;
payload[pos++] = 0x1F;
```

A 1080p profile was tested, but it looked softer/blurrer in the current test conditions. 720p is therefore kept as the reference profile.

## Buffers

```c
#define RTMP_MAX_MESSAGE_SIZE (1024U * 1024U)
```

```cpp
#define RTSP_FRAME_MAX_SIZE (1024 * 1024)
```

The 1 MiB buffers can remain in place for 720p.

## PSRAM

```text
32 MB PSRAM
```

---

# 🔌 Integrated Ethernet

The project uses the integrated:

```text
IP101GRI
RMII
```

| Signal | GPIO |
|---|---:|
| MDC | 31 |
| MDIO | 52 |
| PHY RESET | 51 |
| 50 MHz REF_CLK | 50 |
| TX_EN | 49 |
| TXD0 | 34 |
| TXD1 | 35 |
| CRS_DV | 28 |
| RXD0 | 29 |
| RXD1 | 30 |

REF_CLK is configured as an external input.

---

# 🌡️ AHT20 + BMP280 Sensors

Working I2C configuration:

```text
SDA       = GPIO7
SCL       = GPIO8
Frequency = 100 kHz
```

```c
#define I2C_SDA_GPIO GPIO_NUM_7
#define I2C_SCL_GPIO GPIO_NUM_8
```

Addresses:

```text
AHT20  = 0x38
BMP280 = 0x77
```

Measurements:

```text
AHT20  : temperature + humidity
BMP280 : temperature + pressure in hPa
```

The BMP280 uses the same `i2c_bus` as the AHT20.

---

# 🌐 Web Dashboard

Address:

```text
http://192.168.1.3/
```

Endpoints:

```text
GET  /
GET  /status
GET  /sensors
POST /update
```

The page displays Ethernet status, uptime, low-power settings, AHT20/BMP280 values, IP address, gateway, OTA partition and graphs.

Direct tests:

```text
http://192.168.1.3/status
http://192.168.1.3/sensors
```

> Chart.js is currently loaded from an external CDN. The HTTP endpoints remain local, but the graphs require the browser to load the remote library.

---

# ⚡ OTA

Endpoint:

```text
POST /update
```

Partitions:

```text
factory
ota_0
ota_1
```

---

# 💤 Low Power

Current configuration:

```c
.continuous       = true
.sleep_duration_s = 30
.link_timeout_s   = 20
.idle_timeout_s   = 40
.max_awake_s      = 60
```

With `continuous = true`, deep sleep is disabled.

---

# 📦 Hardware

- Waveshare ESP32-P4-Module-DEV-KIT;
- ESP32-P4;
- ESP32-C6 for Wi-Fi/BLE;
- integrated IP101GRI PHY;
- RJ45;
- OpenGoPro-compatible GoPro;
- AHT20;
- BMP280;
- Windows PC;
- VLC / FFmpeg;
- Ethernet cable;
- stable power supply.

---

# 🛠️ ESP-IDF

```text
ESP-IDF 5.5.2
Target : esp32p4
Flash  : 16 MB, DIO, 80 MHz
PSRAM  : 32 MB
```

Target:

```powershell
idf.py set-target esp32p4
```

---

# 📦 Dependencies

Main components:

```text
nvs_flash
bt / NimBLE
esp_eth
esp_wifi
esp_netif
lwip
esp_http_server
esp_http_client
app_update
i2c_bus
aht20
bmp280
esp_wifi_remote
esp_hosted
esp_media_protocols
media_lib_sal
```

Resolved versions used during development:

```text
ESP-IDF                         5.5.2
espressif/i2c_bus               1.5.2
espressif/aht20                 2.0.0
esp-idf-lib/bmp280              1.0.7
espressif/esp_hosted            1.4.7
espressif/esp_wifi_remote       0.14.5
espressif/esp_media_protocols   0.5.1
espressif/media_lib_sal         0.9.3
```

The current RTSP server uses **`esp_media_protocols`**. Do not reintroduce `espp/rtsp` into this version.

`media_lib_sal` is required for:

```cpp
#include "media_lib_adapter.h"
```

---

# 🗂️ Partition Table

File:

```text
partitions_ota.csv
```

Layout:

```text
nvs
otadata
phy_init
factory
ota_0
ota_1
storage
```

Application partitions are approximately 3 MB each.

---

# 🚀 Build

Normal source change:

```powershell
idf.py build
```

A `fullclean` is not required after every edit.

After major target, dependency or configuration changes:

```powershell
idf.py fullclean
idf.py build
```

---

# ⚡ Flash

Port used during tests:

```text
COM8
```

```powershell
idf.py -p COM8 flash monitor
```

Generic command:

```powershell
idf.py -p COMx flash monitor
```

Exit monitor:

```text
Ctrl + ]
```

---

# 🎬 Normal Use

1. Connect the ESP32-P4 to the PC over USB for the serial monitor.
2. Connect RJ45 Ethernet between the PC and the board.
3. Configure the PC Ethernet interface in the same subnet.
4. Power on the GoPro.
5. Boot/reset the ESP32-P4.
6. Wait for ESP-Hosted.
7. Wait for BLE connection.
8. Wait for the GoPro to join `GoPro-AP_test`.
9. Wait for livestream startup.
10. Check RTMP/H.264 logs.
11. Open VLC.
12. Open:

```text
rtsp://192.168.1.3:8554/stream
```

Dashboard:

```text
http://192.168.1.3/
```

---

# ✅ Expected Logs

## Ethernet

```text
[ETH-P4] Initialisation Ethernet RJ45 interne ESP32-P4 / IP101GRI
[ETH] Driver started
[ETH] Link UP
[ETH_IP] IP=192.168.1.3 GW=0.0.0.0 MASK=255.255.255.0
```

## Wi-Fi

```text
[WIFI] AP iniciado — SSID:GoPro-AP_test IP:192.168.4.1
DHCP server started on interface WIFI_AP_DEF with IP: 192.168.4.1
```

## RTMP

```text
Serveur RTMP prêt : rtmp://192.168.4.1:1935/live/test
Client RTMP connecté : 192.168.4.2
Handshake RTMP terminé
Publication RTMP acceptée sur le stream 1
Configuration AVC
H264 AU #1
```

## RTSP

```text
RTSP server task started URL: rtsp://192.168.1.3:8554
Serveur RTSP TCP demarre : rtsp://192.168.1.3:8554/stream
```

VLC should then trigger:

```text
OPTIONS
DESCRIBE
SETUP
PLAY
Client RTSP en lecture - transport TCP autorise
```

## GoPro

```text
GoPro détectée en BLE
Connexion BLE réussie avec la GoPro
Sécurité BLE activée / pairing OK
GoPro BLE READY
Connexion Wi-Fi GoPro confirmée
SetLivestreamMode
LivestreamStatus state=2 error=0
SetCameraControl EXTERNAL
SetShutter ON accepté
LivestreamStatus state=3 error=0
Live lancé
```

## Sensors

```text
i2c0 bus inited
I2C Bus V2 Config Succeed
AHT20: ...
BMP280 chip id: 0x58
BMP280 OK: ...
```

---

# 🧪 Useful PC Tests

```powershell
ping 192.168.1.3
```

```powershell
Test-NetConnection 192.168.1.3 -Port 8554
```

```powershell
ffplay -rtsp_transport tcp "rtsp://192.168.1.3:8554/stream"
```

```powershell
ffprobe -v error -rtsp_transport tcp -select_streams v:0 -show_entries stream=codec_name,width,height,r_frame_rate,avg_frame_rate -of default=noprint_wrappers=1 "rtsp://192.168.1.3:8554/stream"
```

---

# ⚠️ Troubleshooting

## VLC cannot connect

Check the URL printed at boot:

```text
[VIDEO] Sortie VLC : rtsp://192.168.1.3:8554/stream
```

Then run:

```powershell
ping 192.168.1.3
Test-NetConnection 192.168.1.3 -Port 8554
```

If the running firmware prints another IP, use the address printed by the firmware.

## GoPro shows live mode but VLC has no image

Check:

```text
Client RTMP connecté
Publication RTMP acceptée
Configuration AVC
H264 AU #...
```

`clients=0` means no RTSP client is currently playing.

## Old `10.5.159.170` address

It belongs to an older configuration. The current documented configuration is:

```text
192.168.1.3/24
Gateway 0.0.0.0
```

An old address inside an archived log or README does not change the firmware.

## Sensors show OFFLINE

Check:

```c
#define I2C_SDA_GPIO GPIO_NUM_7
#define I2C_SCL_GPIO GPIO_NUM_8
```

and:

```c
init_sensors();
```

Addresses:

```text
AHT20  = 0x38
BMP280 = 0x77
```

## `BMP280 not found`

Expected chip ID:

```text
0x58
```

## `Message RTMP trop grand`

Current limit:

```text
1 MiB
```

## `Frame H264 trop grande`

Current limit:

```text
1 MiB
```

## Multiple VS Code projects open

Always verify:

```powershell
pwd
git status
```

`fullclean` removes build artifacts; it does not modify network constants in source files.

---

# 🔐 Security

The SSID and password are currently hard-coded:

```text
GoPro-AP_test
GoPro123
```

This is suitable for a laboratory/prototype setup, not a production device.

---

# 🧾 Git

```powershell
git status
git add .
git commit -m "Update ESP32-P4 GoPro BLE RTMP RTSP project"
git push
```

---

# 📍 Final Summary

```text
Board           : Waveshare ESP32-P4-Module-DEV-KIT
Target          : esp32p4
ESP-IDF         : 5.5.2
PSRAM           : 32 MB

BLE/Wi-Fi       : ESP32-C6 + ESP-Hosted
Wi-Fi AP        : GoPro-AP_test
AP IP           : 192.168.4.1
GoPro IP        : typically 192.168.4.2

Video input     : RTMP/TCP
RTMP URL        : rtmp://192.168.4.1:1935/live/test

Video           : H.264
Reference mode  : 720p / 30 fps
Bitrate         : 2.5 → 6 Mbit/s

Video output    : RTSP/TCP
RTSP URL        : rtsp://192.168.1.3:8554/stream

ESP32 Ethernet  : 192.168.1.3/24
PC Ethernet     : 192.168.1.2/24

Dashboard       : http://192.168.1.3/
Status          : http://192.168.1.3/status
Sensors         : http://192.168.1.3/sensors
OTA             : POST /update

I2C SDA         : GPIO7
I2C SCL         : GPIO8
AHT20           : 0x38
BMP280          : 0x77
```
