# ESP32-P4 GoPro BLE/Wi-Fi → RTMP local → RTSP/TCP + Capteurs + Web

## 🇫🇷 Français

Ce projet utilise une **Waveshare ESP32-P4-Module-DEV-KIT** pour piloter automatiquement une **GoPro compatible OpenGoPro** en BLE, lui fournir un point d’accès Wi-Fi, recevoir son flux RTMP directement sur l’ESP32-P4, convertir les données vidéo H.264 pour les exposer en **RTSP/TCP**, et permettre la lecture du live sur un PC avec **VLC**.

Le même firmware gère également :

- l’Ethernet RJ45 intégré de la carte ;
- le Wi-Fi/BLE via l’ESP32-C6 et ESP-Hosted ;
- les capteurs **AHT20** et **BMP280** en I2C ;
- une page web de supervision ;
- les endpoints `/status` et `/sensors` ;
- la mise à jour OTA via `/update` ;
- une logique de récupération du live GoPro après reset ou perte de connexion ;
- une infrastructure low-power, même si le mode actuel est configuré en continu.

La configuration documentée ici correspond au **profil 720p**, choisi car il donne actuellement le meilleur rendu visuel et la meilleure stabilité sur ce projet.

---

## 🧠 Fonctionnement global

```text
                         CONTRÔLE
GoPro  <------------------------------------  ESP32-P4
        BLE / OpenGoPro                       │
                                              │ Wi-Fi AP via ESP32-C6
                                              │ SSID : GoPro-AP_test
                                              │ IP AP : 192.168.4.1
                                              ▼
GoPro Wi-Fi : 192.168.4.2
        │
        │ RTMP/TCP
        │ rtmp://192.168.4.1:1935/live/test
        ▼
ESP32-P4
Serveur RTMP local
        │
        │ extraction AVC / H.264
        │ AVCC → Annex-B
        ▼
Bridge H.264
        │
        ▼
Serveur RTSP/TCP
rtsp://192.168.1.3:8554/stream
        │
        │ Ethernet RJ45
        ▼
PC
VLC / FFmpeg / ffplay
```

Résumé :

```text
BLE       = contrôle de la GoPro
Wi-Fi AP  = connexion GoPro → ESP32-P4
RTMP      = entrée vidéo GoPro → ESP32-P4
H.264     = vidéo transmise sans décodage/réencodage dans l’ESP32
RTSP/TCP  = sortie vidéo ESP32-P4 → PC
Ethernet  = lien local PC ↔ ESP32-P4
HTTP      = dashboard capteurs + statut + OTA
```

Le flux vidéo **ne passe pas par le BLE**.

---

## ✅ État actuel du projet

- ESP32-P4 fonctionnel ;
- ESP32-C6 fonctionnel avec ESP-Hosted ;
- Wi-Fi AP `GoPro-AP_test` fonctionnel ;
- BLE OpenGoPro fonctionnel ;
- connexion automatique de la GoPro au Wi-Fi ;
- serveur RTMP local sur l’ESP32-P4 ;
- réception vidéo H.264 ;
- bridge RTMP → H.264 Annex-B → RTSP ;
- RTSP en TCP ;
- lecture VLC via Ethernet ;
- Ethernet RJ45 interne IP101GRI ;
- IP Ethernet statique `192.168.1.3` ;
- capteurs AHT20 + BMP280 fonctionnels ;
- page web capteurs fonctionnelle ;
- OTA HTTP ;
- PSRAM 32 MB disponible ;
- profil vidéo recommandé : **720p / 30 fps**.

---

## 📁 Structure du projet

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

### Rôle des fichiers principaux

**`eth_hello_main.c`** : démarrage général, Ethernet, IP statique, Wi-Fi AP, événements réseau, serveur RTMP, serveur RTSP, capteurs, HTTP, OTA, low-power et gestionnaire GoPro.

**`gopro_ble.c`** : NimBLE, scan GoPro, pairing, découverte GATT, connexion Wi-Fi, `SetLivestreamMode`, `GetLivestreamStatus`, `SetCameraControl`, `SetShutter` et récupération après perte de connexion.

**`rtmp_ingest.c`** : serveur RTMP TCP local sur le port `1935`, handshake RTMP, commandes AMF, réception AVC, extraction SPS/PPS, conversion AVCC → Annex-B et transfert des Access Units H.264.

**`rtsp_bridge.cpp`** : serveur RTSP basé sur `esp_media_protocols`, port `8554`, H.264, transport TCP.

---

# 🌐 Réseau

## Ethernet ESP32-P4

```text
ESP32-P4 Ethernet : 192.168.1.3
Netmask            : 255.255.255.0
Gateway            : 0.0.0.0
```

Dans `eth_hello_main.c` :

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

## Ethernet du PC

Configuration testée :

```text
PC Ethernet : 192.168.1.2
Netmask      : 255.255.255.0
Gateway      : vide
```

Tests :

```powershell
ping 192.168.1.3
Test-NetConnection 192.168.1.3 -Port 8554
```

Résultat attendu :

```text
TcpTestSucceeded : True
```

> Si le Wi-Fi du PC utilise lui aussi `192.168.1.0/24`, Windows peut choisir la mauvaise interface. Vérifier les routes réseau ou utiliser un autre sous-réseau Ethernet dédié.

## Wi-Fi AP

```text
SSID       : GoPro-AP_test
Password   : GoPro123
Channel    : 11
IP AP      : 192.168.4.1
Netmask    : 255.255.255.0
Gateway AP : 192.168.4.1
```

Wi-Fi/BLE :

```text
ESP32-C6
ESP-Hosted
esp_wifi_remote
SDIO
```

## GoPro

Adresse DHCP observée :

```text
192.168.4.2
```

L’API HTTP de secours cible également :

```text
http://192.168.4.2:8080
```

## RTMP local

La GoPro publie directement vers :

```text
rtmp://192.168.4.1:1935/live/test
```

```c
#define GOPRO_RTMP_URL "rtmp://192.168.4.1:1935/live/test"
#define LOCAL_RTMP_PORT 1935
```

Le PC **n’est plus le serveur RTMP** : le serveur RTMP tourne dans l’ESP32-P4.

## RTSP

URL VLC :

```text
rtsp://192.168.1.3:8554/stream
```

Transport :

```text
RTSP/TCP
RTP interleaved over RTSP TCP
```

---

## 📌 Tableau des adresses

| Élément | Adresse / valeur | Rôle |
|---|---|---|
| PC Ethernet | `192.168.1.2` | Client RTSP |
| ESP32-P4 Ethernet | `192.168.1.3` | HTTP + RTSP |
| Netmask Ethernet | `255.255.255.0` | Sous-réseau local |
| Gateway Ethernet | `0.0.0.0` | Pas de gateway locale |
| RTSP | `rtsp://192.168.1.3:8554/stream` | Sortie vidéo |
| Port RTSP | `8554` | Serveur RTSP |
| ESP32 Wi-Fi AP | `192.168.4.1` | Réseau GoPro |
| GoPro Wi-Fi | `192.168.4.2` typiquement | Client DHCP |
| SSID | `GoPro-AP_test` | AP ESP32 |
| Mot de passe | `GoPro123` | WPA2-PSK |
| RTMP | `rtmp://192.168.4.1:1935/live/test` | Destination GoPro |
| Port RTMP | `1935` | Serveur RTMP local |
| Dashboard | `http://192.168.1.3/` | Interface web |
| AHT20 | `0x38` | Température + humidité |
| BMP280 | `0x77` | Température + pression |

---

# 🔁 Séquence automatique GoPro

```text
1. Boot ESP32-P4
2. Initialisation Ethernet
3. Démarrage ESP32-C6 / ESP-Hosted
4. Création du Wi-Fi AP
5. Démarrage serveur RTMP local
6. Initialisation des capteurs
7. Initialisation NimBLE
8. Attente du lien Ethernet
9. Démarrage RTSP
10. Démarrage HTTP
11. Scan BLE GoPro
12. Connexion BLE
13. Pairing / sécurité
14. Découverte GATT
15. PairingFinish
16. ThirdPartyClientInfo
17. Scan Wi-Fi côté GoPro
18. Détection de GoPro-AP_test
19. RequestConnectNew
20. GoPro rejoint le Wi-Fi ESP32
21. Attente de stabilité Wi-Fi
22. SetLivestreamMode
23. Polling GetLivestreamStatus
24. READY
25. SetCameraControl EXTERNAL
26. SetShutter ON
27. Connexion RTMP de la GoPro
28. Publication RTMP
29. Réception SPS/PPS + H.264
30. LivestreamStatus state=3 STREAMING
31. VLC reçoit le flux RTSP/TCP
```

Le premier lancement peut prendre plusieurs dizaines de secondes.

---

# 🎥 Vidéo

## Profil de référence : 720p

```text
Résolution : 720p
FPS        : 30
Minimum    : 2500 kb/s
Départ     : 4000 kb/s
Maximum    : 6000 kb/s
Lens       : Wide
```

Payload :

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

/* départ 4000 kb/s */
payload[pos++] = 0x48;
payload[pos++] = 0xA0;
payload[pos++] = 0x1F;
```

Le 1080p a été testé, mais le rendu observé était plus flou dans les conditions actuelles. Le 720p reste donc la configuration de référence.

## Buffers

```c
#define RTMP_MAX_MESSAGE_SIZE (1024U * 1024U)
```

```cpp
#define RTSP_FRAME_MAX_SIZE (1024 * 1024)
```

Les buffers de 1 MiB peuvent être conservés en 720p.

## PSRAM

```text
32 MB PSRAM
```

---

# 🔌 Ethernet interne

Le projet utilise le PHY intégré :

```text
IP101GRI
RMII
```

| Signal | GPIO |
|---|---:|
| MDC | 31 |
| MDIO | 52 |
| PHY RESET | 51 |
| REF_CLK 50 MHz | 50 |
| TX_EN | 49 |
| TXD0 | 34 |
| TXD1 | 35 |
| CRS_DV | 28 |
| RXD0 | 29 |
| RXD1 | 30 |

Le REF_CLK est configuré en entrée externe.

---

# 🌡️ Capteurs AHT20 + BMP280

Configuration I2C fonctionnelle :

```text
SDA       = GPIO7
SCL       = GPIO8
Fréquence = 100 kHz
```

```c
#define I2C_SDA_GPIO GPIO_NUM_7
#define I2C_SCL_GPIO GPIO_NUM_8
```

Adresses :

```text
AHT20  = 0x38
BMP280 = 0x77
```

Mesures :

```text
AHT20  : température + humidité
BMP280 : température + pression hPa
```

Le BMP280 est lu sur le même bus `i2c_bus` que l’AHT20.

---

# 🌐 Dashboard Web

Adresse :

```text
http://192.168.1.3/
```

Endpoints :

```text
GET  /
GET  /status
GET  /sensors
POST /update
```

La page affiche l’état Ethernet, l’uptime, les paramètres low-power, les valeurs AHT20/BMP280, l’adresse IP, la gateway, la partition OTA et des graphiques.

Tests directs :

```text
http://192.168.1.3/status
http://192.168.1.3/sensors
```

> Chart.js est actuellement chargé depuis un CDN externe. Les endpoints restent locaux, mais les graphiques nécessitent que le navigateur puisse charger la bibliothèque distante.

---

# ⚡ OTA

Endpoint :

```text
POST /update
```

Partitions utilisées :

```text
factory
ota_0
ota_1
```

---

# 💤 Low Power

Configuration actuelle :

```c
.continuous       = true
.sleep_duration_s = 30
.link_timeout_s   = 20
.idle_timeout_s   = 40
.max_awake_s      = 60
```

Avec `continuous = true`, le système ne passe pas en deep sleep.

---

# 📦 Matériel

- Waveshare ESP32-P4-Module-DEV-KIT ;
- ESP32-P4 ;
- ESP32-C6 pour Wi-Fi/BLE ;
- PHY IP101GRI intégré ;
- RJ45 ;
- GoPro compatible OpenGoPro ;
- AHT20 ;
- BMP280 ;
- PC Windows ;
- VLC / FFmpeg ;
- câble Ethernet ;
- alimentation stable.

---

# 🛠️ ESP-IDF

```text
ESP-IDF 5.5.2
Target : esp32p4
Flash  : 16 MB, DIO, 80 MHz
PSRAM  : 32 MB
```

Target :

```powershell
idf.py set-target esp32p4
```

---

# 📦 Dépendances

Principaux composants :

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

Versions résolues utilisées pendant le développement :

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

Le serveur RTSP actuel repose sur **`esp_media_protocols`**. Ne pas réintroduire `espp/rtsp` dans cette version.

`media_lib_sal` est nécessaire pour :

```cpp
#include "media_lib_adapter.h"
```

---

# 🗂️ Partition Table

Fichier :

```text
partitions_ota.csv
```

Structure :

```text
nvs
otadata
phy_init
factory
ota_0
ota_1
storage
```

Les partitions applicatives font environ 3 MB chacune.

---

# 🚀 Compilation

Modification normale :

```powershell
idf.py build
```

`fullclean` n’est pas nécessaire à chaque fois.

Après un changement important de target, dépendances ou configuration :

```powershell
idf.py fullclean
idf.py build
```

---

# ⚡ Flash

Port utilisé pendant les tests :

```text
COM8
```

```powershell
idf.py -p COM8 flash monitor
```

Commande générique :

```powershell
idf.py -p COMx flash monitor
```

Quitter le monitor :

```text
Ctrl + ]
```

---

# 🎬 Utilisation normale

1. Brancher l’ESP32-P4 au PC en USB pour le monitor.
2. Brancher le RJ45 entre le PC et la carte.
3. Configurer l’Ethernet du PC dans le même sous-réseau.
4. Allumer la GoPro.
5. Démarrer/reset l’ESP32-P4.
6. Attendre ESP-Hosted.
7. Attendre la connexion BLE.
8. Attendre la connexion de la GoPro à `GoPro-AP_test`.
9. Attendre le démarrage du livestream.
10. Vérifier les logs RTMP/H.264.
11. Ouvrir VLC.
12. Ouvrir :

```text
rtsp://192.168.1.3:8554/stream
```

Dashboard :

```text
http://192.168.1.3/
```

---

# ✅ Logs attendus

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

VLC doit ensuite provoquer :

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

## Capteurs

```text
i2c0 bus inited
I2C Bus V2 Config Succeed
AHT20: ...
BMP280 chip id: 0x58
BMP280 OK: ...
```

---

# 🧪 Tests utiles sur le PC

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

# ⚠️ Dépannage

## VLC ne se connecte pas

Vérifier l’URL affichée au boot :

```text
[VIDEO] Sortie VLC : rtsp://192.168.1.3:8554/stream
```

Puis :

```powershell
ping 192.168.1.3
Test-NetConnection 192.168.1.3 -Port 8554
```

Si le firmware affiche une autre IP, utiliser l’adresse réellement affichée par le firmware.

## La GoPro est en live mais VLC n’a pas d’image

Vérifier :

```text
Client RTMP connecté
Publication RTMP acceptée
Configuration AVC
H264 AU #...
```

`clients=0` signifie qu’aucun client RTSP n’est encore en lecture.

## Ancienne adresse `10.5.159.170`

Elle appartient à une ancienne configuration. La configuration actuelle documentée est :

```text
192.168.1.3/24
Gateway 0.0.0.0
```

Une vieille adresse dans un README ou un ancien fichier de log ne change pas le firmware.

## Capteurs OFFLINE

Vérifier :

```c
#define I2C_SDA_GPIO GPIO_NUM_7
#define I2C_SCL_GPIO GPIO_NUM_8
```

et :

```c
init_sensors();
```

Adresses :

```text
AHT20  = 0x38
BMP280 = 0x77
```

## `BMP280 not found`

L’identifiant attendu est :

```text
0x58
```

## `Message RTMP trop grand`

Limite actuelle :

```text
1 MiB
```

## `Frame H264 trop grande`

Limite actuelle :

```text
1 MiB
```

## Plusieurs projets VS Code ouverts

Toujours vérifier :

```powershell
pwd
git status
```

`fullclean` supprime les fichiers de build mais ne modifie pas les constantes réseau du code source.

---

# 🔐 Sécurité

Le SSID et le mot de passe sont actuellement codés en dur :

```text
GoPro-AP_test
GoPro123
```

Adapté à un prototype/laboratoire, pas à un produit final.

---

# 🧾 Git

```powershell
git status
git add .
git commit -m "Update ESP32-P4 GoPro BLE RTMP RTSP project"
git push
```

---

# 📍 Résumé final

```text
Carte           : Waveshare ESP32-P4-Module-DEV-KIT
Target          : esp32p4
ESP-IDF         : 5.5.2
PSRAM           : 32 MB

BLE/Wi-Fi       : ESP32-C6 + ESP-Hosted
Wi-Fi AP        : GoPro-AP_test
AP IP           : 192.168.4.1
GoPro IP        : 192.168.4.2 typiquement

Entrée vidéo    : RTMP/TCP
RTMP URL        : rtmp://192.168.4.1:1935/live/test

Vidéo           : H.264
Profil référence: 720p / 30 fps
Bitrate         : 2.5 → 6 Mbit/s

Sortie vidéo    : RTSP/TCP
RTSP URL        : rtsp://192.168.1.3:8554/stream

Ethernet ESP32  : 192.168.1.3/24
Ethernet PC     : 192.168.1.2/24

Dashboard       : http://192.168.1.3/
Status          : http://192.168.1.3/status
Sensors         : http://192.168.1.3/sensors
OTA             : POST /update

I2C SDA         : GPIO7
I2C SCL         : GPIO8
AHT20           : 0x38
BMP280          : 0x77
```
