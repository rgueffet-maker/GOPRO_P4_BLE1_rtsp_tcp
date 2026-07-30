# ESP32-P4 GoPro BLE/Wi-Fi/RTSP — Guide de démarrage, VS Code, VLC, YouTube et Menuconfig

## 🇫🇷 Guide pratique de démarrage

Ce document sert de **mémo de démarrage** pour le projet :

```text
ESP32-P4 + GoPro BLE
→ Wi-Fi AP ESP32
→ RTMP local sur ESP32-P4
→ H.264
→ RTSP/TCP
→ VLC / FFmpeg / YouTube
```

Il complète le README technique principal.

Configuration de référence actuelle :

```text
Carte           : Waveshare ESP32-P4-Module-DEV-KIT
Target          : esp32p4
ESP-IDF         : 5.5.2
Port utilisé    : COM8

Projet VS Code  :
C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp

ESP Ethernet    : 192.168.1.3
PC Ethernet     : 192.168.1.2
Masque          : 255.255.255.0
Gateway ETH     : aucune / 0.0.0.0

Wi-Fi AP ESP    : 192.168.4.1
GoPro           : 192.168.4.2 typiquement

RTMP GoPro      : rtmp://192.168.4.1:1935/live/test
RTSP VLC        : rtsp://192.168.1.3:8554/stream
Dashboard       : http://192.168.1.3/

Vidéo actuelle  : 720p / 30 fps
```

---

# 🚀 1. Ouvrir LE BON projet dans VS Code

Le dossier à ouvrir est :

```text
C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp
```

Dans VS Code :

```text
File
→ Open Folder
→ C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp
```

La racine doit contenir au minimum :

```text
main/
managed_components/
CMakeLists.txt
dependencies.lock
partitions_ota.csv
sdkconfig
readme.md
```

Et dans `main/` :

```text
CMakeLists.txt
eth_hello_main.c
gopro_ble.c
gopro_ble.h
idf_component.yml
rtmp_ingest.c
rtmp_ingest.h
rtsp_bridge.cpp
rtsp_bridge.h
```

Si VS Code est ouvert sur un autre projet ESP32, **ne compile pas avant de vérifier le dossier du terminal**.

---

# 🖥️ 2. Ouvrir le bon terminal ESP-IDF

La méthode recommandée dans VS Code :

```text
Ctrl + Shift + P
→ ESP-IDF: Open ESP-IDF Terminal
```

Le terminal doit avoir l’environnement ESP-IDF actif.

Un terminal correct ressemble généralement à :

```text
(venv) PS C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp>
```

Vérifier immédiatement :

```powershell
pwd
```

Le résultat doit pointer vers :

```text
C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp
```

Vérifier ESP-IDF :

```powershell
idf.py --version
```

Version utilisée par ce projet :

```text
ESP-IDF v5.5.2
```

Vérifier Git si nécessaire :

```powershell
git status
```

---

# ⚠️ 3. Si plusieurs projets ESP32 sont ouverts

Il est possible d’avoir en parallèle :

```text
projet USB
projet BLE/Wi-Fi/RTSP
autre projet ESP-IDF
```

Ils peuvent avoir :

```text
sdkconfig différents
menuconfig différents
sources différentes
targets différents
build/ différents
```

Ce n’est pas un problème **tant que chaque terminal est ouvert dans le bon dossier**.

Avant chaque compilation importante :

```powershell
pwd
```

Pour ce projet, on veut :

```text
...\eth_hello-main_ble_S4_rtsp
```

Changer de projet VS Code **ne nécessite pas** de faire `erase-flash`.

Changer de projet **ne nécessite pas systématiquement** de faire `fullclean`.

Chaque projet doit garder son propre :

```text
sdkconfig
build/
dependencies.lock
managed_components/
```

---

# 🎯 4. Target ESP32-P4

Le target correct est :

```text
esp32p4
```

Le `sdkconfig` actuel contient :

```text
CONFIG_IDF_TARGET="esp32p4"
CONFIG_IDF_TARGET_ESP32P4=y
```

Pour un projet déjà configuré correctement, il n’est pas nécessaire de refaire `set-target` à chaque démarrage.

Pour une nouvelle copie du projet uniquement, si le target n’est pas configuré :

```powershell
idf.py set-target esp32p4
```

Puis vérifier soigneusement le `sdkconfig`.

> `idf.py set-target` est une commande de configuration du projet, pas une commande à lancer avant chaque build.

---

# 🔌 5. Préparer les connexions avant de lancer

Configuration normale :

```text
USB PC → ESP32-P4
    sert au flash + monitor

RJ45 PC → ESP32-P4
    sert au dashboard + RTSP

GoPro allumée
    BLE + Wi-Fi vers l’ESP32
```

Les capteurs AHT20/BMP280 peuvent rester connectés normalement.

I2C actuellement fonctionnel :

```text
SDA : GPIO7
SCL : GPIO8
```

---

# 🌐 6. Configurer l’Ethernet du PC

Le firmware utilise actuellement :

```text
ESP32-P4 : 192.168.1.3
Masque   : 255.255.255.0
Gateway  : 0.0.0.0
```

Le PC doit être par exemple :

```text
PC       : 192.168.1.2
Masque   : 255.255.255.0
Gateway  : vide
DNS      : inutile pour ce lien
```

Le Wi-Fi du PC peut rester connecté à Internet.

Attention : si le Wi-Fi du PC utilise lui aussi :

```text
192.168.1.x
```

Windows peut avoir deux routes vers le même réseau.

Dans ce cas vérifier :

```powershell
Get-NetIPConfiguration
```

et :

```powershell
Get-NetRoute -DestinationPrefix "192.168.1.0/24"
```

---

# 🧪 7. Tester le réseau AVANT VLC

Après le boot de l’ESP32, tester :

```powershell
ping 192.168.1.3
```

Puis :

```powershell
Test-NetConnection 192.168.1.3 -Port 8554
```

Résultat attendu :

```text
TcpTestSucceeded : True
```

Dashboard :

```text
http://192.168.1.3/
```

Endpoints :

```text
http://192.168.1.3/status
http://192.168.1.3/sensors
```

---

# 🔨 8. Compilation normale

Pour une modification normale du code :

```powershell
idf.py build
```

Puis :

```powershell
idf.py -p COM8 flash monitor
```

Ou directement, si le build précédent est déjà à jour :

```powershell
idf.py -p COM8 flash monitor
```

Sortir du monitor :

```text
Ctrl + ]
```

---

# 🧹 9. `fullclean` : quand l’utiliser

Commande :

```powershell
idf.py fullclean
```

Puis :

```powershell
idf.py build
idf.py -p COM8 flash monitor
```

Utiliser `fullclean` surtout après :

```text
changement important de sdkconfig
changement de target
changement de dépendances
problème de build incohérent
changement important de CMake
```

Ne pas faire `fullclean` simplement parce qu’on passe du projet USB au projet BLE.

`fullclean` efface les fichiers générés dans `build/`.

Il ne doit pas modifier :

```text
eth_hello_main.c
gopro_ble.c
sdkconfig
adresses IP écrites dans les sources
```

---

# 💣 10. `erase-flash` : seulement en dépannage

Commande :

```powershell
idf.py -p COM8 erase-flash
```

Puis :

```powershell
idf.py build
idf.py -p COM8 flash monitor
```

À utiliser seulement si nécessaire, par exemple :

```text
NVS corrompue
ancien pairing BLE impossible à récupérer
tests nécessitant réellement une flash vierge
état persistant incohérent
```

`erase-flash` efface aussi les données persistantes en flash, notamment la NVS.

Donc **ne pas le faire à chaque essai**.

---

# ✅ 11. Logs à vérifier au démarrage

## PSRAM

On veut retrouver :

```text
Found 32MB PSRAM device
Speed: 200MHz
SPI SRAM memory test OK
Adding pool of 32768K of PSRAM memory to heap allocator
```

## Ethernet

```text
[ETH] Driver started
[ETH] Link UP
[ETH_IP] IP=192.168.1.3 GW=0.0.0.0 MASK=255.255.255.0
```

## Wi-Fi AP

```text
[WIFI] AP iniciado — SSID:GoPro-AP_test IP:192.168.4.1
```

## RTMP

```text
Serveur RTMP prêt : rtmp://192.168.4.1:1935/live/test
```

## RTSP

```text
RTSP server task started URL: rtsp://192.168.1.3:8554
Serveur RTSP TCP demarre : rtsp://192.168.1.3:8554/stream
```

## Capteurs

```text
i2c0 bus inited
I2C Bus V2 Config Succeed
AHT20 ...
BMP280 chip id: 0x58
BMP280 OK ...
```

## GoPro BLE

```text
GoPro détectée en BLE
Connexion BLE réussie
Sécurité BLE activée / pairing OK
GoPro BLE READY
```

## GoPro Wi-Fi

```text
Client connecté
DHCP server assigned IP ... 192.168.4.2
Connexion Wi-Fi GoPro confirmée
```

## Live

```text
SetLivestreamMode
LivestreamStatus state=2 error=0
SetCameraControl EXTERNAL
SetShutter ON accepté
```

Puis :

```text
Client RTMP connecté : 192.168.4.2
Handshake RTMP terminé
Publication RTMP acceptée
Configuration AVC
H264 AU #1
```

Et enfin :

```text
LivestreamStatus state=3 error=0
Live lancé
```

---

# 🎥 12. Ouvrir le live dans VLC

Attendre idéalement que les logs montrent :

```text
Publication RTMP acceptée
Configuration AVC
H264 AU #...
```

Puis dans VLC :

```text
Média
→ Ouvrir un flux réseau
```

Adresse :

```text
rtsp://192.168.1.3:8554/stream
```

Quand VLC se connecte, les logs RTSP doivent montrer :

```text
OPTIONS
DESCRIBE
SETUP
PLAY
Client RTSP en lecture - transport TCP autorise
```

---

# 🧪 13. Tester avec ffplay

```powershell
ffplay -rtsp_transport tcp "rtsp://192.168.1.3:8554/stream"
```

---

# 🔎 14. Vérifier le flux avec ffprobe

```powershell
ffprobe -v error -rtsp_transport tcp -select_streams v:0 -show_entries stream=codec_name,width,height,r_frame_rate,avg_frame_rate -of default=noprint_wrappers=1 "rtsp://192.168.1.3:8554/stream"
```

Avec le profil actuel, on attend :

```text
codec_name=h264
width=1280
height=720
```

La valeur FPS peut être présentée différemment selon les timestamps du stream.

---

# 📺 15. Envoyer le live sur YouTube

Architecture :

```text
GoPro
→ Wi-Fi
→ ESP32-P4 RTMP
→ H.264
→ ESP32-P4 RTSP/TCP
→ PC
→ FFmpeg
→ RTMPS
→ YouTube Live
```

Le PC joue donc le rôle d’encodeur final pour YouTube.

---

## 15.1 Préparer YouTube Studio

Dans YouTube :

```text
YouTube Studio
→ Créer
→ Passer au direct
→ Flux / Stream
```

Créer ou sélectionner un flux.

Récupérer :

```text
URL du serveur
Clé de flux
```

Pour FFmpeg, préférer l’URL **RTMPS** proposée par YouTube.

Ne jamais :

```text
mettre la clé dans Git
mettre la clé dans le README
publier la clé
envoyer la clé dans une capture d’écran publique
```

La clé de stream doit rester secrète.

La première activation du live sur une chaîne YouTube peut nécessiter un délai d’activation côté YouTube.

---

## 15.2 Variables PowerShell

Dans PowerShell :

```powershell
$YT_URL="COLLER_ICI_URL_RTMPS_YOUTUBE"
$YT_KEY="COLLER_ICI_CLE_DE_STREAM"
```

Exemple de logique :

```text
$YT_URL = URL serveur fournie par YouTube
$YT_KEY = clé de stream fournie par YouTube
```

Ne pas enregistrer la vraie clé dans le projet.

---

# ▶️ 16. Commande YouTube recommandée — 720p / 30 fps

Le profil actuel de la GoPro est en 720p / 30 fps.

YouTube accepte H.264 en RTMP/RTMPS et recommande notamment :

```text
720p30
H.264
CBR
images clés toutes les 2 secondes
AAC
```

Commande PowerShell recommandée :

```powershell
ffmpeg -hide_banner -loglevel warning -stats `
-thread_queue_size 2048 `
-rtsp_transport tcp `
-analyzeduration 10000000 `
-probesize 10000000 `
-fflags "+genpts+discardcorrupt" `
-i "rtsp://192.168.1.3:8554/stream" `
-f lavfi -i "anullsrc=channel_layout=stereo:sample_rate=44100" `
-map 0:v:0 -map 1:a:0 `
-vf "scale=1280:720:force_original_aspect_ratio=decrease,pad=1280:720:(ow-iw)/2:(oh-ih)/2" `
-c:v libx264 `
-preset veryfast `
-pix_fmt yuv420p `
-r 30 `
-g 60 `
-keyint_min 60 `
-sc_threshold 0 `
-bf 2 `
-refs 1 `
-b:v 4000k `
-minrate 4000k `
-maxrate 4000k `
-bufsize 8000k `
-c:a aac `
-b:a 128k `
-ar 44100 `
-ac 2 `
-f flv "$YT_URL/$YT_KEY"
```

Cette commande :

```text
lit le RTSP en TCP
sort en 1280×720
force 30 fps
utilise H.264
utilise une GOP de 60 images = 2 s à 30 fps
ajoute un audio silencieux AAC
envoie le tout à YouTube
```

Le `anullsrc` est utile car le flux GoPro actuel est traité comme vidéo seule dans le serveur RTSP.

---

# 📈 17. Bitrate YouTube 720p

Pour 240p à 720p / 30 fps, la documentation YouTube actuelle indique :

```text
minimum      : 3 Mbit/s
maximum      : 8 Mbit/s
recommandé   : 4 Mbit/s
```

D’où :

```powershell
-b:v 4000k
-minrate 4000k
-maxrate 4000k
```

Si un test spécifique nécessite davantage de marge qualité, un bitrate plus élevé dans la plage acceptée peut être testé, mais **4 Mbit/s est le réglage de référence YouTube pour 720p30**.

---

# 🖥️ 18. Si le PC manque de puissance pour FFmpeg

Changer uniquement :

```powershell
-preset veryfast
```

par :

```powershell
-preset superfast
```

Cela réduit l’utilisation CPU.

La compression peut être un peu moins efficace, mais le live est plus facile à encoder en temps réel.

Surveiller FFmpeg :

```text
fps=
speed=
bitrate=
```

On veut idéalement :

```text
speed >= 1.0x
```

Si `speed` reste sous `1.0x`, l’ordinateur n’encode pas assez vite.

---

# 🛑 19. Arrêter le live YouTube

Dans le terminal FFmpeg :

```text
q
```

ou :

```text
Ctrl + C
```

Puis terminer le stream dans YouTube Studio si nécessaire.

Ne pas couper brutalement l’alimentation ESP32 avant d’avoir arrêté le test si l’on veut garder des logs propres.

---

# ⚙️ 20. MENUCONFIG — paramètres importants

Ouvrir :

```powershell
idf.py menuconfig
```

Le plus important est de **conserver le `sdkconfig` fonctionnel fourni avec le projet**.

Ne modifier ces options que si nécessaire.

---

## 20.1 Target

Target attendu :

```text
esp32p4
```

Vérification dans `sdkconfig` :

```text
CONFIG_IDF_TARGET="esp32p4"
CONFIG_IDF_TARGET_ESP32P4=y
```

---

## 20.2 Serial flasher config

Configuration fonctionnelle actuelle :

```text
Flash mode      : DIO
Flash frequency : 80 MHz
Flash size      : 16 MB
Monitor baud    : 115200
```

Correspondance `sdkconfig` :

```text
CONFIG_ESPTOOLPY_FLASHMODE_DIO=y
CONFIG_ESPTOOLPY_FLASHMODE="dio"

CONFIG_ESPTOOLPY_FLASHFREQ_80M=y
CONFIG_ESPTOOLPY_FLASHFREQ="80m"

CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="16MB"

CONFIG_ESPTOOLPY_MONITOR_BAUD=115200
```

Ne pas changer ces paramètres si la carte boote correctement.

---

## 20.3 Partition Table

Configuration :

```text
Custom partition table
```

Fichier :

```text
partitions_ota.csv
```

Correspondance :

```text
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"
CONFIG_PARTITION_TABLE_FILENAME="partitions_ota.csv"
CONFIG_PARTITION_TABLE_OFFSET=0x8000
```

Le projet utilise notamment :

```text
nvs
otadata
phy_init
factory
ota_0
ota_1
storage
```

Ne pas passer sur une table `Single factory app` : le projet possède une logique OTA.

---

# 🧠 21. MENUCONFIG — PSRAM

La PSRAM est essentielle car les buffers vidéo RTMP/RTSP sont placés en mémoire externe.

Configuration fonctionnelle :

```text
ESP PSRAM : activée
Mode      : HEX
Speed     : 200 MHz
Boot init : activé
CAPS alloc: activé
Memory test : activé
```

Correspondance actuelle :

```text
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_HEX=y
CONFIG_SPIRAM_SPEED_200M=y
CONFIG_SPIRAM_SPEED=200
CONFIG_SPIRAM_BOOT_HW_INIT=y
CONFIG_SPIRAM_BOOT_INIT=y
CONFIG_SPIRAM_USE_CAPS_ALLOC=y
CONFIG_SPIRAM_MEMTEST=y
```

Important :

```text
CONFIG_SPIRAM_USE_MALLOC n’est pas nécessaire dans cette version
```

Le code alloue explicitement les gros buffers avec les capacités PSRAM.

Au boot, toujours vérifier :

```text
Found 32MB PSRAM device
Speed: 200MHz
SPI SRAM memory test OK
```

---

# 🔵 22. MENUCONFIG — Bluetooth / NimBLE

Cette carte est particulière :

```text
ESP32-P4 = MCU principal
ESP32-C6 = Wi-Fi + BLE
communication = ESP-Hosted / SDIO
```

Le `sdkconfig` fonctionnel contient :

```text
CONFIG_BT_ENABLED=y
CONFIG_BT_NIMBLE_ENABLED=y
CONFIG_BT_CONTROLLER_DISABLED=y
```

Le contrôleur Bluetooth interne au P4 est donc **désactivé**.

C’est normal dans ce projet : le transport radio est fourni par l’ESP32-C6.

Options NimBLE importantes :

```text
CONFIG_BT_NIMBLE_GATT_CLIENT=y
CONFIG_BT_NIMBLE_SECURITY_ENABLE=y
CONFIG_BT_NIMBLE_SM_LEGACY=y
CONFIG_BT_NIMBLE_SM_SC=y
CONFIG_BT_NIMBLE_LL_CFG_FEAT_LE_ENCRYPTION=y
CONFIG_BT_NIMBLE_NVS_PERSIST=y
```

Le code affiche volontairement ces options au démarrage pour vérifier qu’elles sont activées.

Ne pas désactiver :

```text
Security
NVS Persist
encryption
GATT Client
```

sinon l’appairage et les commandes OpenGoPro risquent de ne plus fonctionner.

---

# 📡 23. ESP-Hosted / esp_wifi_remote

Le Wi-Fi et le transport BLE vers l’ESP32-C6 sont apportés par les dépendances :

```yaml
espressif/esp_wifi_remote: "==0.14.*"
espressif/esp_hosted: "==1.4.*"
```

Le C6 communique avec le P4 en SDIO.

Logs attendus :

```text
ESP Hosted
SDIO Host operating in STREAMING MODE
Received INIT event from ESP32 peripheral
Features supported:
WLAN
HCI over SDIO
BLE only
```

Ne pas modifier les GPIO SDIO utilisés par ESP-Hosted.

Ils font partie de la communication interne P4 ↔ C6.

---

# 🌐 24. Ethernet

Le projet utilise l’Ethernet interne de la carte :

```text
PHY : IP101GRI
RMII
```

Il ne faut pas activer une configuration W5500 de l’ancien projet.

Le mapping Ethernet est défini directement dans `eth_hello_main.c`.

IP actuelle :

```text
192.168.1.3/24
```

Si l’IP doit être changée, modifier la fonction :

```c
static void set_static_ip(void)
```

et non `menuconfig`.

---

# 🌡️ 25. I2C capteurs

Configuration fonctionnelle actuelle dans le code :

```c
#define I2C_SDA_GPIO GPIO_NUM_7
#define I2C_SCL_GPIO GPIO_NUM_8
```

Bus :

```text
I2C_NUM_0
100 kHz
```

Adresses :

```text
AHT20  : 0x38
BMP280 : 0x77
```

Cette partie n’est pas à reconfigurer dans `menuconfig` tant que le projet fonctionne.

---

# 📦 26. Dépendances importantes

Dans `main/idf_component.yml`, garder les dépendances utilisées par le projet, notamment :

```yaml
dependencies:
  idf:
    version: ">=5.5.0"

  espressif/i2c_bus: "*"
  espressif/aht20: "*"
  esp-idf-lib/bmp280: "*"

  espressif/esp_wifi_remote: "==0.14.*"
  espressif/esp_hosted: "==1.4.*"

  espressif/esp_media_protocols: "==0.5.1"
```

Le projet RTSP actuel utilise :

```text
esp_media_protocols
media_lib_sal
```

Ne pas remplacer le bridge actuel par une ancienne implémentation RTSP provenant d’un autre projet.

---

# 🔍 27. Vérification rapide du sdkconfig depuis PowerShell

Pour vérifier les paramètres importants sans ouvrir `menuconfig` :

```powershell
Select-String -Path .\sdkconfig -Pattern 'CONFIG_IDF_TARGET=|CONFIG_ESPTOOLPY_FLASHMODE=|CONFIG_ESPTOOLPY_FLASHFREQ=|CONFIG_ESPTOOLPY_FLASHSIZE=|CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=|CONFIG_SPIRAM=|CONFIG_SPIRAM_MODE_HEX=|CONFIG_SPIRAM_SPEED_200M=|CONFIG_BT_NIMBLE_ENABLED=|CONFIG_BT_CONTROLLER_DISABLED=|CONFIG_BT_NIMBLE_SECURITY_ENABLE=|CONFIG_BT_NIMBLE_NVS_PERSIST='
```

On veut notamment retrouver :

```text
esp32p4
dio
80m
16MB
partitions_ota.csv
SPIRAM activée
HEX
200 MHz
NimBLE activé
BT controller disabled
Security activée
NVS Persist activé
```

---

# 🧭 28. Routine quotidienne recommandée

Au début d’une session :

```powershell
cd C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp
pwd
git status
idf.py --version
```

Puis :

```powershell
idf.py build
idf.py -p COM8 flash monitor
```

Attendre :

```text
Ethernet UP
RTSP démarré
BLE connecté
GoPro Wi-Fi connectée
Publication RTMP
H264 AU
STREAMING
```

Puis ouvrir :

```text
http://192.168.1.3/
```

et/ou :

```text
rtsp://192.168.1.3:8554/stream
```

---

# 🆘 29. Si VLC ne marche pas

Ne pas commencer par modifier le code.

Faire dans cet ordre :

```powershell
ping 192.168.1.3
```

Puis :

```powershell
Test-NetConnection 192.168.1.3 -Port 8554
```

Puis vérifier les logs :

```text
RTSP server task started
Serveur RTSP TCP demarre
```

Puis vérifier la vidéo entrante :

```text
Client RTMP connecté
Publication RTMP acceptée
Configuration AVC
H264 AU
```

Si `ping` échoue :

```text
problème réseau / IP / route / câble
```

Si ping fonctionne mais port 8554 échoue :

```text
serveur RTSP non démarré
```

Si port 8554 fonctionne mais aucune `H264 AU` :

```text
problème GoPro → RTMP
```

Si RTSP + H264 fonctionnent mais VLC reste vide :

```text
regarder OPTIONS / DESCRIBE / SETUP / PLAY dans les logs
```

---

# 🆘 30. Si le projet semble compiler une ancienne configuration

Toujours vérifier :

```powershell
pwd
```

Puis rechercher une ancienne adresse uniquement dans les sources :

```powershell
Get-ChildItem .\main -Recurse -Include *.c,*.cpp,*.h | Select-String "10.5.159.170"
```

Et l’adresse actuelle :

```powershell
Get-ChildItem .\main -Recurse -Include *.c,*.cpp,*.h | Select-String "192.168.1.3"
```

Les anciennes IP peuvent apparaître dans :

```text
README
anciens logs de build
archives
```

sans être utilisées par le firmware.

---

# 🔄 31. Passer du projet USB au projet BLE/Wi-Fi

Projet USB et projet BLE/Wi-Fi peuvent rester dans deux fenêtres VS Code différentes.

Pour revenir au projet BLE/Wi-Fi :

```text
1. sélectionner sa fenêtre VS Code
2. ouvrir son terminal ESP-IDF
3. faire pwd
4. vérifier le dossier
5. build
6. flash
```

Il n’est normalement pas nécessaire de :

```text
erase-flash
changer l’IP
recréer sdkconfig
refaire menuconfig
```

simplement parce que le projet USB a été utilisé juste avant.

---

# 🛡️ 32. Avant de modifier Menuconfig

Si le projet fonctionne :

```text
NE PAS modifier menuconfig sans raison.
```

Avant un gros changement, sauvegarder :

```powershell
Copy-Item .\sdkconfig .\sdkconfig.backup
```

Après une modification, comparer :

```powershell
git diff -- sdkconfig
```

ou :

```powershell
Compare-Object (Get-Content .\sdkconfig.backup) (Get-Content .\sdkconfig)
```

---

# 📌 33. Commandes essentielles — résumé

```powershell
# Aller dans le projet
cd C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp

# Vérifier
pwd
git status
idf.py --version

# Config
idf.py menuconfig

# Build
idf.py build

# Flash + monitor
idf.py -p COM8 flash monitor

# Test réseau
ping 192.168.1.3
Test-NetConnection 192.168.1.3 -Port 8554

# RTSP
ffplay -rtsp_transport tcp "rtsp://192.168.1.3:8554/stream"

# Dashboard
http://192.168.1.3/
```

---

# 📍 Résumé final

```text
DOSSIER PROJET
C:\projet_esp32\eth_hello-main\eth_hello-main_ble_S4_rtsp

TARGET
esp32p4

ESP-IDF
5.5.2

FLASH
16 MB
DIO
80 MHz

PSRAM
32 MB
HEX
200 MHz

PC ETHERNET
192.168.1.2/24

ESP32 ETHERNET
192.168.1.3/24
gateway 0.0.0.0

GOPRO AP
GoPro-AP_test
192.168.4.1

GOPRO
192.168.4.2 typiquement

RTMP
rtmp://192.168.4.1:1935/live/test

RTSP VLC
rtsp://192.168.1.3:8554/stream

WEB
http://192.168.1.3/

CAPTEURS
SDA GPIO7
SCL GPIO8
AHT20 0x38
BMP280 0x77

VIDÉO
720p
30 fps

YOUTUBE
PC reçoit RTSP
FFmpeg encode
RTMPS → YouTube
720p30 de référence : 4 Mbit/s
keyframe : 2 secondes
audio : AAC 128 kbit/s
```

---

## Note YouTube

Les paramètres YouTube de ce document ont été vérifiés le **30 juillet 2026** dans l’aide officielle YouTube pour les encodeurs Live.

YouTube recommande actuellement RTMP/RTMPS, un intervalle d’image clé de 2 secondes, CBR, et pour 240p–720p à 30 fps une valeur recommandée de 4 Mbit/s (plage indiquée 3 à 8 Mbit/s).
