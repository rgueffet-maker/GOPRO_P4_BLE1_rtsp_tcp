/**
 * ESP32-P4-Module-DEV-KIT — GoPro BLE Live via Wi-Fi AP + Ethernet RJ45
 *
 * Ciclo de trabajo:
 *   1. Boot desde deep sleep (RTC timer)
 *   2. Inicializar sensores + Ethernet
 *   3. Esperar link Ethernet (timeout configurable)
 *   4. Servir peticiones HTTP
 *   5. Si no hay petición durante IDLE_TIMEOUT_S → apagar ETH → deep sleep
 *   6. Si no hay link en LINK_TIMEOUT_S         → deep sleep directamente
 *   7. Si llevamos despiertos MAX_AWAKE_S        → dormir igualmente
 *
 * Todos los parámetros de temporización están en lp_config al principio.
 */

#include <stdio.h>      //printf
#include <string.h>     //chaines
//#include <time.h>     
#include "rtmp_ingest.h"
#include "rtsp_bridge.h" 
 

#include "esp_ota_ops.h"  //partitions OTA
#include "esp_system.h"
#include "esp_sleep.h"  //sommeil
#include "esp_timer.h"  //timer
#include "gopro_ble.h"  //pour appeler les fonctions de gopro.c

#include "freertos/FreeRTOS.h"  //noyau freertos
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"


#include "i2c_bus.h"  //bibliotheque
#include "aht20.h"
//#include "bmp280.h"
#include "esp_http_client.h"

#define LOCAL_RTMP_PORT 1935

/* Handle global del wrapper i2cdev_bus_wrapper.c */
//extern i2c_bus_device_handle_t g_bmp280_bus_dev;
//i2c_bus_device_handle_t g_bmp280_bus_dev = NULL;

#include "esp_event.h"  //esp
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "esp_eth.h"
#include "esp_mac.h"
#include "esp_wifi.h"

//poont d'acces wifi que l'esp va créer
#define WIFI_AP_SSID      "GoPro-AP_test"
#define WIFI_AP_PASS      "GoPro123"
#define WIFI_AP_CHANNEL   11
#define WIFI_AP_MAX_CONN  1
#define WIFI_AP_IP        "192.168.4.1"
#define WIFI_AP_GW        "192.168.4.1"
#define WIFI_AP_NETMASK   "255.255.255.0"

#include "esp_eth_mac.h"
#include "esp_eth_phy.h"
#include "esp_eth_mac_esp.h"
#include "esp_eth_phy_802_3.h"


static esp_netif_t *s_wifi_ap_netif = NULL;  //Pointeur vers l'interface réseau du point d'accès Wi-Fi.
static esp_err_t gopro_http_shutter_stop(void);


/* ================================================================== */
/*  PARÁMETROS DE LOW POWER — edita aquí                               */
/* ================================================================== */
typedef struct {
    bool     continuous;         /* true = nunca dormir (modo siempre activo) */
    uint32_t sleep_duration_s;   /* tiempo dormido entre ciclos       */
    uint32_t link_timeout_s;     /* max espera para que ETH negocie   */
    uint32_t idle_timeout_s;     /* inactividad antes de dormir        */
    uint32_t max_awake_s;        /* tiempo maximo despierto en total   */
} lp_config_t;

static const lp_config_t LP = {
    .continuous       = true, /* true = nunca dormir                 */
    .sleep_duration_s = 30,    /* tiempo dormido entre ciclos         */
    .link_timeout_s   = 20,     /* si no hay link en 8 s -> dormir     */
    .idle_timeout_s   = 40,    /* 10 s sin peticion -> dormir         */
    .max_awake_s      = 60,    /* maximo 60 s despierto               */
};

/* ================================================================== */
/*  Broches ESP32-P4-Module-DEV-KIT                                    */
/* ================================================================== */

/*
 * Capteurs I2C : gardés ici pour compatibilité avec ton ancien main.c.
 * Si tu n'utilises pas les capteurs sur la P4, laisse init_sensors() commenté.
 */
#define I2C_SDA_GPIO          GPIO_NUM_7
#define I2C_SCL_GPIO          GPIO_NUM_8

/*
 * Ethernet intégré ESP32-P4-Module-DEV-KIT / IP101GRI / RMII.
 * D'après le routage Waveshare :
 *   MDC  = GPIO31
 *   MDIO = GPIO52
 *   RST  = GPIO51
 *   REF_CLK entrée = GPIO50
 *   TX_EN=GPIO49, TXD0=GPIO34, TXD1=GPIO35
 *   CRS_DV=GPIO28, RXD0=GPIO29, RXD1=GPIO30
 */
#define P4_ETH_MDC_GPIO       GPIO_NUM_31
#define P4_ETH_MDIO_GPIO      GPIO_NUM_52
#define P4_ETH_PHY_RST_GPIO   GPIO_NUM_51
#define P4_ETH_REF_CLK_GPIO   GPIO_NUM_50
#define P4_ETH_PHY_ADDR       ESP_ETH_PHY_ADDR_AUTO

/* Adresses I2C des capteurs */
#define BMP280_ADDR_ACTUAL    0x77
#define AHT20_ADDR_ACTUAL     0x38

static const char *TAG = "LP_SENSORS";

/* ================================================================== */
/*  RTC memory — persiste durante deep sleep    Mémoire RTC – persiste pendant le deep sleep                       */
/* ================================================================== */
typedef struct {
    uint32_t boot_count;
    uint32_t total_sleep_s;
    float    last_aht_temp;
    float    last_aht_hum;
    float    last_bmp_temp;
    float    last_bmp_press;
    bool     last_aht_valid;
    bool     last_bmp_valid;
} rtc_data_t;

static RTC_DATA_ATTR rtc_data_t rtc;
//Ces handles représentent les "périphériques" sur le bus I2C créés par la bibliothèque i2c_bus.
static i2c_bus_device_handle_t s_aht20_bus_dev = NULL;
static i2c_bus_device_handle_t s_bmp280_bus_dev = NULL;
/* ================================================================== */
/*  Estado global                                                       */
/* ================================================================== */
#define ETH_LINK_UP_BIT   BIT0 //On définit deux bits qui seront utilisés dans un groupe d'événements (EventGroup) FreeRTOS pour signaler l'état de la liaison Ethernet
#define ETH_LINK_DOWN_BIT BIT1



static EventGroupHandle_t  s_eth_eg       = NULL;
static SemaphoreHandle_t   s_sensor_mutex = NULL;

static i2c_bus_handle_t    s_i2c_bus    = NULL;
static aht20_dev_handle_t  s_aht20_dev  = NULL;

static bool  s_aht20_ok   = false;
static bool  s_bmp280_ok  = false;
static float s_aht_temp   = 0.0f;
static float s_aht_hum    = 0.0f;
static float s_bmp_temp   = 0.0f;
static float s_bmp_press  = 0.0f;

static esp_netif_t     *s_eth_netif  = NULL;
static esp_eth_handle_t s_eth_handle = NULL;
static httpd_handle_t   s_http_srv   = NULL;

/* timestamp de boot (µs) para calcular tiempo despierto */
static int64_t s_boot_us = 0;

/* contador de peticiones HTTP activas (protegido por mutex ligero) */
static volatile int s_active_requests = 0;
/* Dernière activité HTTP reçue, en secondes depuis le boot.
 * Cette variable évite de rater les requêtes très rapides :
 * chaque handler HTTP met à jour ce timestamp dès qu'une requête arrive.
 */
static volatile int32_t s_last_request_s = 0;
static volatile bool s_gopro_wifi_connected = false;

/*
 * Vaut true uniquement quand le live est réellement lancé.
 * Mis à true par gopro_mark_livestream_started(),
 * après réponse SetShutter status=0.
 */
static volatile bool s_gopro_recovery_done = false;
static volatile bool s_gopro_recovery_in_progress = false;
static volatile bool s_gopro_http_recovery_done = false;
static volatile bool s_gopro_live_failed = false;
static volatile int64_t s_next_live_attempt_ms = 0;
static volatile bool s_gopro_boot_cleanup_done = false;




/* ================================================================== */
/*  Utilidades de tiempo                                                */
/* ================================================================== */
static int32_t awake_seconds(void)  //retourne le nombre de secondes écoulées depuis le démarrage de l'ESP32
{
    return (int32_t)((esp_timer_get_time() - s_boot_us) / 1000000LL);
}

/* ================================================================== */
/*  Deep sleep                                                          */
/* ================================================================== */
static void go_to_sleep(const char *reason) //met l'ESP32 en sommeil profond (deep sleep) si le mode continu n'est pas activé
{
    if (LP.continuous) {
        ESP_LOGW(TAG, "go_to_sleep(%s) ignorado — modo continuo activo", reason);
        return;
    }
    ESP_LOGI(TAG, "Durmiendo (%s). Ciclo #%lu | despierto %lds | "
             "próximo wake en %lus",
             reason, (unsigned long)rtc.boot_count,
             (long)awake_seconds(),
             (unsigned long)LP.sleep_duration_s);

    /* Arrêter d'abord les serveurs vidéo pour libérer leurs sockets. */
    rtmp_ingest_stop();

    /* Shutdown ordenado: HTTP -> netif -> ETH driver -> GPIO
     * El orden importa: detach netif antes de stop evita
     * los errores de rm_mac_filter en el EMAC. */
    if (s_http_srv) {
        httpd_stop(s_http_srv);
        s_http_srv = NULL;
        ESP_LOGI(TAG, "[LP] HTTP server detenido");
    }
    if (s_eth_handle) {
        /*
         * Orden correcto para evitar rm_mac_filter errors:
         * 1. esp_eth_stop() — para la negociacion y el DMA
         * 2. El driver emite DISCONNECTED/STOP internamente
         * El glue de netif recibe el evento y limpia sus filtros
         * de forma ordenada dentro del propio stack de eventos.
         */
        esp_eth_stop(s_eth_handle);
        vTaskDelay(pdMS_TO_TICKS(200));
        ESP_LOGI(TAG, "[LP] ETH detenido");
    }
    /*
     * Le W5500 n'est plus alimenté par le GPIO16 de l'ESP32-ETH02.
     * On maintient simplement son entrée RESET à 0 avant le deep sleep.
     * Au prochain réveil, init_ethernet() libérera RESET et refera un
     * démarrage propre du contrôleur.
     */
    ESP_LOGI(TAG,
         "[LP] Ethernet P4 interne : arrêt logiciel seulement");

    /* Guardar últimas lecturas en RTC memory */
    if (xSemaphoreTake(s_sensor_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        rtc.last_aht_temp  = s_aht_temp;
        rtc.last_aht_hum   = s_aht_hum;
        rtc.last_bmp_temp  = s_bmp_temp;
        rtc.last_bmp_press = s_bmp_press;
        rtc.last_aht_valid = s_aht20_ok;
        rtc.last_bmp_valid = s_bmp280_ok;
        xSemaphoreGive(s_sensor_mutex);
    }

    rtc.total_sleep_s += LP.sleep_duration_s;

    esp_sleep_enable_timer_wakeup((uint64_t)LP.sleep_duration_s * 1000000ULL);
    esp_deep_sleep_start();
}

/* ================================================================== */
/*  AHT20 bare-metal helpers — via i2c_bus (sin driver/i2c.h)         */
/* ================================================================== */
//Fonctions d'accès aux capteurs

static void aht20_hw_trigger(void)
{
    // mem_address=0xAC es el comando, data son los dos bytes restantes
    uint8_t data[2] = {0x33, 0x00};
    i2c_bus_write_bytes(s_aht20_bus_dev, 0xAC, sizeof(data), data);
}

static esp_err_t aht20_hw_read(float *temp, float *hum)
{
    uint8_t buf[6] = {0};
    // mem_address=0 significa leer sin registro previo (raw read)
    esp_err_t ret = i2c_bus_read_bytes(s_aht20_bus_dev, 0, sizeof(buf), buf);
    if (ret != ESP_OK) return ret;
    if (buf[0] & 0x80) return ESP_ERR_NOT_FINISHED;  // busy flag

    uint32_t rh = ((uint32_t)buf[1] << 12) | ((uint32_t)buf[2] << 4) | (buf[3] >> 4);
    uint32_t rt = (((uint32_t)buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];
    *hum  = (float)rh / 1048576.0f * 100.0f;
    *temp = (float)rt / 1048576.0f * 200.0f - 50.0f;
    return ESP_OK;
}
/* ================================================================== */
/*  BMP280 bare-metal helpers — via i2c_bus                           */
/* ================================================================== */

#define BMP280_REG_ID         0xD0
#define BMP280_REG_RESET      0xE0
#define BMP280_REG_CTRL_MEAS  0xF4
#define BMP280_REG_CONFIG     0xF5
#define BMP280_REG_PRESS_MSB  0xF7
#define BMP280_REG_CALIB00    0x88
#define BMP280_REG_CALIB_LEN  24

struct bmp280_calib {
    uint16_t dig_T1;
    int16_t  dig_T2;
    int16_t  dig_T3;
    uint16_t dig_P1;
    int16_t  dig_P2;
    int16_t  dig_P3;
    int16_t  dig_P4;
    int16_t  dig_P5;
    int16_t  dig_P6;
    int16_t  dig_P7;
    int16_t  dig_P8;
    int16_t  dig_P9;
};

static struct bmp280_calib bmp_cal;

static esp_err_t bmp280_init_simple(void)
{
    uint8_t chip_id = 0;
    esp_err_t ret = i2c_bus_read_bytes(s_bmp280_bus_dev, BMP280_REG_ID, 1, &chip_id);
    if (ret != ESP_OK || chip_id != 0x58) {
        ESP_LOGW(TAG, "BMP280 not found (ID=0x%02x)", chip_id);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "BMP280 chip id: 0x%02X", chip_id);

    // Lecture des coefficients de calibration
    uint8_t calib_raw[BMP280_REG_CALIB_LEN];
    ret = i2c_bus_read_bytes(s_bmp280_bus_dev, BMP280_REG_CALIB00, BMP280_REG_CALIB_LEN, calib_raw);
    if (ret != ESP_OK) return ret;

    bmp_cal.dig_T1 = (uint16_t)(calib_raw[1] << 8) | calib_raw[0];
    bmp_cal.dig_T2 = (int16_t)((calib_raw[3] << 8) | calib_raw[2]);
    bmp_cal.dig_T3 = (int16_t)((calib_raw[5] << 8) | calib_raw[4]);
    bmp_cal.dig_P1 = (uint16_t)((calib_raw[7] << 8) | calib_raw[6]);
    bmp_cal.dig_P2 = (int16_t)((calib_raw[9] << 8) | calib_raw[8]);
    bmp_cal.dig_P3 = (int16_t)((calib_raw[11]<< 8) | calib_raw[10]);
    bmp_cal.dig_P4 = (int16_t)((calib_raw[13]<< 8) | calib_raw[12]);
    bmp_cal.dig_P5 = (int16_t)((calib_raw[15]<< 8) | calib_raw[14]);
    bmp_cal.dig_P6 = (int16_t)((calib_raw[17]<< 8) | calib_raw[16]);
    bmp_cal.dig_P7 = (int16_t)((calib_raw[19]<< 8) | calib_raw[18]);
    bmp_cal.dig_P8 = (int16_t)((calib_raw[21]<< 8) | calib_raw[20]);
    bmp_cal.dig_P9 = (int16_t)((calib_raw[23]<< 8) | calib_raw[22]);

    // Configuration : normal mode, oversampling x1 pour temp et press
    uint8_t ctrl_meas = 0x27;
    ret = i2c_bus_write_bytes(s_bmp280_bus_dev, BMP280_REG_CTRL_MEAS, 1, &ctrl_meas);
    if (ret != ESP_OK) return ret;
    uint8_t config = 0xA0;
    ret = i2c_bus_write_bytes(s_bmp280_bus_dev, BMP280_REG_CONFIG, 1, &config);
    return ret;
}

static esp_err_t bmp280_read_simple(float *temp, float *press)
{
    uint8_t data[6];
    esp_err_t ret = i2c_bus_read_bytes(s_bmp280_bus_dev, BMP280_REG_PRESS_MSB, 6, data);
    if (ret != ESP_OK) return ret;

    int32_t adc_P = ((uint32_t)data[0] << 12) | ((uint32_t)data[1] << 4) | (data[2] >> 4);
    int32_t adc_T = ((uint32_t)data[3] << 12) | ((uint32_t)data[4] << 4) | (data[5] >> 4);

    // Compensation température (formule Bosch)
    int32_t var1, var2;
    var1 = ((((adc_T >> 3) - ((int32_t)bmp_cal.dig_T1 << 1))) * ((int32_t)bmp_cal.dig_T2)) >> 11;
    var2 = (((((adc_T >> 4) - ((int32_t)bmp_cal.dig_T1)) * ((adc_T >> 4) - ((int32_t)bmp_cal.dig_T1))) >> 12) *
            ((int32_t)bmp_cal.dig_T3)) >> 14;
    int32_t t_fine = var1 + var2;
    *temp = (t_fine * 5 + 128) >> 8;  // en centièmes de °C
    *temp = *temp / 100.0f;            // conversion en °C

    // Compensation pression
    int64_t pvar1, pvar2, p;
    pvar1 = ((int64_t)t_fine) - 128000;
    pvar2 = pvar1 * pvar1 * (int64_t)bmp_cal.dig_P6;
    pvar2 = pvar2 + ((pvar1 * (int64_t)bmp_cal.dig_P5) << 17);
    pvar2 = pvar2 + (((int64_t)bmp_cal.dig_P4) << 35);
    pvar1 = ((pvar1 * pvar1 * (int64_t)bmp_cal.dig_P3) >> 8) + ((pvar1 * (int64_t)bmp_cal.dig_P2) << 12);
    pvar1 = (((((int64_t)1) << 47) + pvar1)) * ((int64_t)bmp_cal.dig_P1) >> 33;
    if (pvar1 == 0) { *press = 0; return ESP_OK; }
    p = 1048576 - adc_P;
    p = (((p << 31) - pvar2) * 3125) / pvar1;
    pvar1 = (((int64_t)bmp_cal.dig_P9) * ((p >> 13) * (p >> 13))) >> 25;
    pvar2 = (((int64_t)bmp_cal.dig_P8) * p) >> 19;
    p = ((p + pvar1 + pvar2) >> 8) + (((int64_t)bmp_cal.dig_P7) << 4);
    *press = (float)p / 25600.0f;  // en hPa

    return ESP_OK;
}
static void read_sensors(void)// lit les deux capteurs de manière thread-safe
{
    if (xSemaphoreTake(s_sensor_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;

    if (s_aht20_ok) {
        aht20_hw_trigger();
        vTaskDelay(pdMS_TO_TICKS(80));
        float t = 0, h = 0;
        if (aht20_hw_read(&t, &h) == ESP_OK) {
            s_aht_temp = t; s_aht_hum = h;
        } else { s_aht20_ok = false; }
    }
    if (s_bmp280_ok) {

    float t = 0;
    float p = 0;

    if (bmp280_read_simple(&t, &p) == ESP_OK) {

        s_bmp_temp  = t;
        s_bmp_press = p;

    } else {

        s_bmp280_ok = false;
    }
}

    xSemaphoreGive(s_sensor_mutex);
}
/* ================================================================== */
/*  Sensores                                                            */
/* ================================================================== */
static void init_sensors(void)//initialise le bus I2C et les deux capteurs au démarrage
{
    /*
     * Estrategia para coexistencia AHT20 (i2c_bus) + BMP280 (i2cdev):
     *
     * En ESP-IDF v5.x ambas librerias llaman a i2c_new_master_bus()
     * y la segunda falla con ESP_ERR_INVALID_STATE.
     *
     * Solucion: crear el bus con i2c_bus primero, obtener el handle
     * nativo (i2c_master_bus_handle_t) e inyectarlo en i2cdev mediante
     * i2cdev_init_port(). Asi i2cdev reutiliza el bus existente en lugar
     * de intentar crear uno nuevo.
     */


    /* 1. Crear bus I2C via i2c_bus (necesario para AHT20) */
    const i2c_config_t i2c_conf = {
        .mode             = I2C_MODE_MASTER,
        .sda_io_num       = I2C_SDA_GPIO,
        .sda_pullup_en    = GPIO_PULLUP_ENABLE,
        .scl_io_num       = I2C_SCL_GPIO,
        .scl_pullup_en    = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    s_i2c_bus = i2c_bus_create(I2C_NUM_0, &i2c_conf);
    if (!s_i2c_bus) {
        ESP_LOGE(TAG, "No se pudo crear bus I2C");
        return;
    }

    /* 2. i2cdev no se usa — BMP280 se inicializa via wrapper local
     *    definido en este mismo fichero (ver seccion BMP280 WRAPPER). */
    /* 3. AHT20 — inicializar bus device, luego leer con helpers bare-metal */
    aht20_i2c_config_t aht_cfg = {
        .bus_inst = s_i2c_bus,
        .i2c_addr = AHT20_ADDRRES_0,
    };
    if (aht20_new_sensor(&aht_cfg, &s_aht20_dev) == ESP_OK) {
        // Crear device handle para los helpers bare-metal
        s_aht20_bus_dev = i2c_bus_device_create(s_i2c_bus, 0x38, 0);

        vTaskDelay(pdMS_TO_TICKS(500));
        aht20_hw_trigger();
        vTaskDelay(pdMS_TO_TICKS(80));
        float t = 0, h = 0;
        if (aht20_hw_read(&t, &h) == ESP_OK) {
            s_aht20_ok = true;
            s_aht_temp = t; s_aht_hum = h;
            ESP_LOGI(TAG, "AHT20: %.2f°C  %.2f%%", t, h);
        } else {
            ESP_LOGW(TAG, "AHT20: lectura inicial fallo");
            aht20_del_sensor(s_aht20_dev);
            s_aht20_dev = NULL;
        }
    }
    /* 4. BMP280 via wrapper (i2cdev_bus_wrapper.c sobre i2c_bus)
     *    g_bmp280_bus_dev es el handle que el wrapper usa para
     *    redirigir las llamadas i2c_dev_read/write a i2c_bus. */
    /* 4. BMP280 via i2c_bus puro (sin i2cdev) */

s_bmp280_bus_dev = i2c_bus_device_create(
    s_i2c_bus,
    BMP280_ADDR_ACTUAL,
    0);

if (!s_bmp280_bus_dev) {

    ESP_LOGW(TAG, "BMP280: i2c_bus_device_create fallo");

} else {

    vTaskDelay(pdMS_TO_TICKS(10));
    if (bmp280_init_simple() == ESP_OK) {

        s_bmp280_ok = true;

        float t = 0;
        float p = 0;

        if (bmp280_read_simple(&t, &p) == ESP_OK) {

            s_bmp_temp  = t;
            s_bmp_press = p;
        }

        ESP_LOGI(TAG,
                 "BMP280 OK: %.2f°C  %.2fhPa",
                 s_bmp_temp,
                 s_bmp_press);

    } else {

        ESP_LOGW(TAG, "BMP280 init fallo");
    }
}
}

    

/* ================================================================== */
/*  HTTP handlers                                                       */
/* ================================================================== */
//Le serveur HTTP expose plusieurs routes. Chaque handler suit le même schéma :

//Incrémenter s_active_requests et mettre à jour s_last_request_s pour la gestion du low-power.

//Effectuer l'action demandée.

//Décrémenter s_active_requests.

static esp_err_t options_handler(httpd_req_t *req)//Répond aux requêtes HTTP OPTIONS
{
    s_active_requests++;
    s_last_request_s = awake_seconds();

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_send(req, NULL, 0);

    s_active_requests--;
    return ESP_OK;
}


static esp_err_t sensors_get_handler(httpd_req_t *req) //Appelle read_sensors() pour obtenir les dernières mesures
{
    s_active_requests++;
    s_last_request_s = awake_seconds();
    read_sensors();

    char at[16]="null", ah[16]="null", bt[16]="null", bp[16]="null";
    if (xSemaphoreTake(s_sensor_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_aht20_ok) { snprintf(at,16,"%.2f",s_aht_temp); snprintf(ah,16,"%.2f",s_aht_hum); }
        if (s_bmp280_ok){ snprintf(bt,16,"%.2f",s_bmp_temp); snprintf(bp,16,"%.2f",s_bmp_press); }
        xSemaphoreGive(s_sensor_mutex);
    }

    char resp[256];
    snprintf(resp, sizeof(resp),
        "{\"ok\":true,"
        "\"aht20\":{\"detected\":%s,\"temperature\":%s,\"humidity\":%s},"
        "\"bmp280\":{\"detected\":%s,\"temperature\":%s,\"pressure_hpa\":%s},"
        "\"uptime_s\":%ld,\"boot_count\":%lu}",
        s_aht20_ok?"true":"false", at, ah,
        s_bmp280_ok?"true":"false", bt, bp,
        (long)awake_seconds(), (unsigned long)rtc.boot_count);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    esp_err_t err = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    s_active_requests--;
    return err;
}

static esp_err_t status_get_handler(httpd_req_t *req) //Renvoie un JSON avec l'état du système : adresse IP, gateway, partition OTA active, statut des capteurs, paramètres low-power.
{
    s_active_requests++;
    s_last_request_s = awake_seconds();

    esp_netif_ip_info_t ip = {0};
    esp_netif_get_ip_info(s_eth_netif, &ip);
    const esp_partition_t *running = esp_ota_get_running_partition();

    char resp[768];
    snprintf(resp, sizeof(resp),
        "{\"ok\":true,"
        "\"ip\":\"" IPSTR "\","
        "\"gw\":\"" IPSTR "\","
        "\"netmask\":\"" IPSTR "\","
        "\"running_partition\":\"%s\","
        "\"aht20_detected\":%s,"
        "\"bmp280_detected\":%s,"
        "\"uptime_s\":%ld,"
        "\"boot_count\":%lu,"
        "\"continuous\":%s,"
        "\"sleep_duration_s\":%lu,"
        "\"idle_timeout_s\":%lu,"
        "\"max_awake_s\":%lu}",
        IP2STR(&ip.ip), IP2STR(&ip.gw), IP2STR(&ip.netmask),
        running ? running->label : "unknown",
        s_aht20_ok?"true":"false",
        s_bmp280_ok?"true":"false",
        (long)awake_seconds(),
        (unsigned long)rtc.boot_count,
        LP.continuous?"true":"false",
        (unsigned long)LP.sleep_duration_s,
        (unsigned long)LP.idle_timeout_s,
        (unsigned long)LP.max_awake_s);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    esp_err_t err = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    s_active_requests--;
    return err;
}

static esp_err_t root_get_handler(httpd_req_t *req) //Génère une page HTML complète avec des graphiques Chart.js, des jauges et des informations en direct.
{
    s_active_requests++;
    s_last_request_s = awake_seconds();
    httpd_resp_set_type(req, "text/html");

    const char *head =
        "<!doctype html><html lang='es'>"
        "<head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>ESP32 LP Sensors</title>"
        "<style>"
        "*{box-sizing:border-box;margin:0;padding:0}"
        "body{font-family:'Courier New',monospace;background:#0a0c10;color:#c9d1d9;padding:16px}"
        ".topbar{display:flex;align-items:center;justify-content:space-between;"
        "  padding-bottom:12px;border-bottom:1px solid #21262d;margin-bottom:16px}"
        ".title{font-size:13px;font-weight:700;letter-spacing:.12em;color:#e6edf3}"
        ".badge{font-size:10px;padding:2px 8px;border-radius:3px;font-weight:700;letter-spacing:.08em}"
        ".badge-ok{background:#0d2a0d;color:#3fb950;border:1px solid #238636}"
        ".badge-off{background:#2d0f0f;color:#f85149;border:1px solid #6e2020}"
        ".badge-warn{background:#2a1f00;color:#d29922;border:1px solid #6e4c00}"
        ".live{font-size:11px;color:#8b949e;display:flex;align-items:center;gap:6px}"
        ".dot{width:7px;height:7px;border-radius:50%;background:#3fb950}"
        ".grid4{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:10px;margin-bottom:14px}"
        ".grid2{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-bottom:14px}"
        "@media(max-width:640px){.grid4{grid-template-columns:repeat(2,1fr)}.grid2{grid-template-columns:1fr}}"
        ".metric{background:#0d1117;border:1px solid #21262d;border-radius:6px;padding:12px 14px}"
        ".mlabel{font-size:10px;color:#8b949e;letter-spacing:.1em;text-transform:uppercase;margin-bottom:6px}"
        ".mval{font-size:26px;font-weight:700;color:#e6edf3}"
        ".munit{font-size:12px;color:#8b949e;margin-left:3px}"
        ".msub{font-size:10px;margin-top:5px}"
        ".chart-card{background:#0d1117;border:1px solid #21262d;border-radius:6px;padding:14px}"
        ".chart-hdr{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px}"
        ".chart-title{font-size:10px;color:#8b949e;text-transform:uppercase;letter-spacing:.1em}"
        ".legend{display:flex;gap:12px;font-size:10px;color:#8b949e}"
        ".ld{width:8px;height:8px;border-radius:1px;display:inline-block;margin-right:3px}"
        ".lp-card{background:#0d1117;border:1px solid #21262d;border-radius:6px;padding:12px 14px;margin-bottom:14px}"
        ".lp-row{display:flex;gap:20px;flex-wrap:wrap;font-size:11px;color:#8b949e}"
        ".lp-item{display:flex;flex-direction:column;gap:2px}"
        ".lp-val{font-size:13px;color:#e6edf3}"
        ".progress-bar{background:#161b22;border-radius:4px;height:6px;overflow:hidden;margin-top:8px}"
        ".progress-fill{height:100%;border-radius:4px;background:#378ADD;transition:width 1s linear}"
        ".sep{height:1px;background:#21262d;margin:14px 0}"
        ".inforow{display:flex;gap:20px;flex-wrap:wrap;font-size:11px;color:#8b949e}"
        ".iitem{display:flex;flex-direction:column;gap:2px}"
        ".ival{font-size:12px;color:#e6edf3}"
        ".ticker{font-size:10px;color:#484f58;text-align:right;margin-top:10px}"
        "</style></head><body>";

    const char *body1 =
        "<div class='topbar'>"
        "  <div style='display:flex;align-items:center;gap:10px'>"
        "    <span class='title'>ESP32 LP · SENSOR DASHBOARD · OTA TEST2 </span>"
        "    <span class='badge badge-ok'>ETH ONLINE</span>"
        "  </div>"
        "  <div class='live'><div class='dot'></div><span id='tick'>LIVE</span></div>"
        "</div>"

        "<div class='lp-card'>"
        "  <div class='lp-row'>"
        "    <div class='lp-item'><span style='font-size:9px;letter-spacing:.1em;text-transform:uppercase;color:#8b949e'>Ciclo</span>"
        "      <span class='lp-val' id='lp-boot'>-</span></div>"
        "    <div class='lp-item'><span style='font-size:9px;letter-spacing:.1em;text-transform:uppercase;color:#8b949e'>Despierto</span>"
        "      <span class='lp-val' id='lp-up'>-</span></div>"
        "    <div class='lp-item'><span style='font-size:9px;letter-spacing:.1em;text-transform:uppercase;color:#8b949e'>Sleep</span>"
        "      <span class='lp-val' id='lp-sleep'>-</span></div>"
        "    <div class='lp-item'><span style='font-size:9px;letter-spacing:.1em;text-transform:uppercase;color:#8b949e'>Idle timeout</span>"
        "      <span class='lp-val' id='lp-idle'>-</span></div>"
        "    <div class='lp-item'><span style='font-size:9px;letter-spacing:.1em;text-transform:uppercase;color:#8b949e'>Max despierto</span>"
        "      <span class='lp-val' id='lp-max'>-</span></div>"
        "  </div>"
        "  <div class='progress-bar'><div class='progress-fill' id='awake-bar' style='width:0%'></div></div>"
        "</div>"

        "<div class='grid4'>"
        "  <div class='metric'><div class='mlabel'>AHT20 Temp</div>"
        "    <div><span class='mval' id='v-at'>--</span><span class='munit'>°C</span></div>"
        "    <div class='msub'><span id='s-aht' class='badge'>--</span></div></div>"
        "  <div class='metric'><div class='mlabel'>AHT20 Hum</div>"
        "    <div><span class='mval' id='v-ah'>--</span><span class='munit'>%</span></div>"
        "    <div class='msub'>&nbsp;</div></div>"
        "  <div class='metric'><div class='mlabel'>BMP280 Temp</div>"
        "    <div><span class='mval' id='v-bt'>--</span><span class='munit'>°C</span></div>"
        "    <div class='msub'><span id='s-bmp' class='badge'>--</span></div></div>"
        "  <div class='metric'><div class='mlabel'>Presión</div>"
        "    <div><span class='mval' id='v-bp'>--</span><span class='munit'>hPa</span></div>"
        "    <div class='msub'>&nbsp;</div></div>"
        "</div>";

    const char *body2 =
        "<div class='grid2'>"
        "  <div class='chart-card'>"
        "    <div class='chart-hdr'>"
        "      <span class='chart-title'>Temperatura</span>"
        "      <div class='legend'>"
        "        <span><span class='ld' style='background:#378ADD'></span>AHT20</span>"
        "        <span><span class='ld' style='background:#EF9F27'></span>BMP280</span>"
        "      </div></div>"
        "    <div style='position:relative;width:100%;height:160px'><canvas id='cTemp'></canvas></div>"
        "  </div>"
        "  <div class='chart-card'>"
        "    <div class='chart-hdr'>"
        "      <span class='chart-title'>Humedad / Presión</span>"
        "      <div class='legend'>"
        "        <span><span class='ld' style='background:#1D9E75'></span>Hum</span>"
        "        <span><span class='ld' style='background:#D4537E'></span>hPa</span>"
        "      </div></div>"
        "    <div style='position:relative;width:100%;height:160px'><canvas id='cHP'></canvas></div>"
        "  </div>"
        "</div>"

        "<div class='sep'></div>"
        "<div class='inforow'>"
        "  <div class='iitem'><span style='font-size:9px;color:#8b949e;letter-spacing:.1em;text-transform:uppercase'>IP</span>"
        "    <span class='ival' id='ip'>-</span></div>"
        "  <div class='iitem'><span style='font-size:9px;color:#8b949e;letter-spacing:.1em;text-transform:uppercase'>Gateway</span>"
        "    <span class='ival' id='gw'>-</span></div>"
        "  <div class='iitem'><span style='font-size:9px;color:#8b949e;letter-spacing:.1em;text-transform:uppercase'>Partición</span>"
        "    <span class='ival' id='part'>-</span></div>"
        "  <div class='iitem'><span style='font-size:9px;color:#8b949e;letter-spacing:.1em;text-transform:uppercase'>OTA</span>"
        "    <span class='ival'>POST /update</span></div>"
        "</div>"
        "<div class='ticker' id='counter'>muestras: 0</div>";

    const char *script =
        "<script src='https://cdnjs.cloudflare.com/ajax/libs/Chart.js/4.4.1/chart.umd.js'></script>"
        "<script>"
        "const MAX=40;"
        "const mkLabels=()=>Array(MAX).fill('');"
        "const mkData=()=>Array(MAX).fill(null);"
        "const sharedOpts={"
        "  responsive:true,maintainAspectRatio:false,"
        "  animation:{duration:400},"
        "  plugins:{legend:{display:false}},"
        "  elements:{point:{radius:0},line:{tension:0.4,borderWidth:1.5}}"
        "};"
        "const gridColor='rgba(255,255,255,.06)';"
        "const mkScale=cb=>({grid:{color:gridColor},ticks:{font:{size:9},color:'#484f58',callback:cb}});"

        "const cT=new Chart(document.getElementById('cTemp'),{"
        "  type:'line',"
        "  data:{labels:mkLabels(),datasets:["
        "    {label:'AHT20',data:mkData(),borderColor:'#378ADD',backgroundColor:'rgba(55,138,221,.08)',fill:true},"
        "    {label:'BMP280',data:mkData(),borderColor:'#EF9F27',backgroundColor:'rgba(239,159,39,.08)',fill:true}"
        "  ]},"
        "  options:{...sharedOpts,scales:{x:{display:false},y:mkScale(v=>v==null?'':v.toFixed(1)+'°')}}"
        "});"
        "const cH=new Chart(document.getElementById('cHP'),{"
        "  type:'line',"
        "  data:{labels:mkLabels(),datasets:["
        "    {label:'Hum',data:mkData(),borderColor:'#1D9E75',backgroundColor:'rgba(29,158,117,.08)',fill:true,yAxisID:'yL'},"
        "    {label:'hPa',data:mkData(),borderColor:'#D4537E',backgroundColor:'rgba(212,83,126,.08)',fill:true,yAxisID:'yR'}"
        "  ]},"
        "  options:{...sharedOpts,scales:{"
        "    x:{display:false},"
        "    yL:{position:'left',grid:{color:gridColor},ticks:{font:{size:9},color:'rgba(29,158,117,.8)',callback:v=>v==null?'':v.toFixed(0)+'%'}},"
        "    yR:{position:'right',grid:{display:false},ticks:{font:{size:9},color:'rgba(212,83,126,.8)',callback:v=>v==null?'':v.toFixed(0)}}"
        "  }}"
        "});"

        "function push(c,vals){"
        "  if(c.data.labels.length>=MAX){c.data.labels.shift();c.data.datasets.forEach(d=>d.data.shift());}"
        "  c.data.labels.push('');vals.forEach((v,i)=>c.data.datasets[i].data.push(v));c.update('none');"
        "}"
        "function setBadge(id,ok){"
        "  const el=document.getElementById(id);"
        "  el.textContent=ok?'ONLINE':'OFFLINE';"
        "  el.className='badge '+(ok?'badge-ok':'badge-off');"
        "}"
        "function txt(id,v){document.getElementById(id).textContent=v;}"
        "function fmt(v,d){return(v===null||v===undefined)?'--':Number(v).toFixed(d||2);}"

        "let count=0,elapsed=0,maxAwake=60;"
        "async function refresh(){"
        "  try{"
        "    const sj=await(await fetch('/status',{cache:'no-store'})).json();"
        "    txt('ip',sj.ip||'-');txt('gw',sj.gw||'-');txt('part',sj.running_partition||'-');"
        "    txt('lp-boot','#'+sj.boot_count);"
        "    txt('lp-up', sj.uptime_s+'s');"
        "    txt('lp-sleep', sj.continuous?'—':sj.sleep_duration_s+'s');"
        "    txt('lp-idle', sj.idle_timeout_s+'s');"
        "    txt('lp-max', sj.continuous?'—':sj.max_awake_s+'s');"
        "    maxAwake=sj.max_awake_s||60;"
        "    const pct=Math.min(100,Math.round(sj.uptime_s/maxAwake*100));"
        "    document.getElementById('awake-bar').style.width=pct+'%';"
        "    document.getElementById('awake-bar').style.background=pct>80?'#f85149':pct>60?'#d29922':'#378ADD';"
        "  }catch(e){}"
        "  try{"
        "    const j=await(await fetch('/sensors',{cache:'no-store'})).json();"
        "    const aOk=!!(j.aht20&&j.aht20.detected);"
        "    const bOk=!!(j.bmp280&&j.bmp280.detected);"
        "    setBadge('s-aht',aOk);setBadge('s-bmp',bOk);"
        "    txt('v-at',fmt(j.aht20?j.aht20.temperature:null,1));"
        "    txt('v-ah',fmt(j.aht20?j.aht20.humidity:null,1));"
        "    txt('v-bt',fmt(j.bmp280?j.bmp280.temperature:null,1));"
        "    txt('v-bp',fmt(j.bmp280?j.bmp280.pressure_hpa:null,1));"
        "    push(cT,[aOk?j.aht20.temperature:null,bOk?j.bmp280.temperature:null]);"
        "    push(cH,[aOk?j.aht20.humidity:null,bOk?j.bmp280.pressure_hpa:null]);"
        "    count++;elapsed=0;"
        "    txt('counter','muestras: '+count);"
        "  }catch(e){}"
        "}"
        "refresh();"
        "setInterval(refresh,3000);"
        "setInterval(()=>{elapsed++;txt('tick','LIVE — actualizado hace '+elapsed+'s');},1000);"
        "</script></body></html>";
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
    httpd_resp_send_chunk(req, head,   HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, body1,  HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, body2,  HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, script, HTTPD_RESP_USE_STRLEN);
    esp_err_t err = httpd_resp_send_chunk(req, NULL, 0);
    s_active_requests--;
    return err;
}

static esp_err_t ota_post_handler(httpd_req_t *req)//Reçoit un firmware binaire via HTTP POST sur /update
{
    s_active_requests++;
    s_last_request_s = awake_seconds();
    const esp_partition_t *up = esp_ota_get_next_update_partition(NULL);
    if (!up) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        s_active_requests--;
        return ESP_FAIL;
    }

    esp_ota_handle_t h = 0;
    if (esp_ota_begin(up, OTA_SIZE_UNKNOWN, &h) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_begin failed");
        s_active_requests--;
        return ESP_FAIL;
    }

    char buf[1024];
    int remaining = req->content_len;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
        if (n <= 0 || esp_ota_write(h, buf, n) != ESP_OK) {
            esp_ota_abort(h);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write failed");
            s_active_requests--;
            return ESP_FAIL;
        }
        remaining -= n;
    }

    if (esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(up) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA finalize failed");
        s_active_requests--;
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OTA OK. Rebooting...");
    vTaskDelay(pdMS_TO_TICKS(500));
    return ESP_OK;
}

/* ================================================================== */
/*  HTTP server                                                         */
/* ================================================================== */
static httpd_handle_t start_webserver(void)
{
    httpd_config_t cfg  = HTTPD_DEFAULT_CONFIG();
    cfg.server_port     = 80;
    cfg.max_uri_handlers = 8;

    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) return NULL;

    const httpd_uri_t uris[] = {
        { .uri="/*",      .method=HTTP_OPTIONS, .handler=options_handler  },
        { .uri="/",       .method=HTTP_GET,  .handler=root_get_handler    },
        { .uri="/status", .method=HTTP_GET,  .handler=status_get_handler  },
        { .uri="/sensors",.method=HTTP_GET,  .handler=sensors_get_handler },
        { .uri="/update", .method=HTTP_POST, .handler=ota_post_handler    },
    };
    for (int i = 0; i < 5; i++) httpd_register_uri_handler(srv, &uris[i]);
    ESP_LOGI(TAG, "HTTP server iniciado");
    return srv;
}

/* ================================================================== */
/*  Ethernet                                                            */
/* ================================================================== */
static void on_eth_event(void *arg,
                         esp_event_base_t base,
                         int32_t id,
                         void *data)
{
    switch (id) {
        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "[ETH] Driver started");
            break;

        case ETHERNET_EVENT_STOP:
            ESP_LOGW(TAG, "[ETH] Driver stopped");

            xEventGroupClearBits(s_eth_eg, ETH_LINK_UP_BIT);
            xEventGroupSetBits(s_eth_eg, ETH_LINK_DOWN_BIT);
            break;

        case ETHERNET_EVENT_CONNECTED: {
            uint8_t mac[6] = {0};

            esp_eth_ioctl(
                s_eth_handle,
                ETH_CMD_G_MAC_ADDR,
                mac
            );

            ESP_LOGI(
                TAG,
                "[ETH] Link UP -- MAC %02x:%02x:%02x:%02x:%02x:%02x",
                mac[0], mac[1], mac[2],
                mac[3], mac[4], mac[5]
            );

            xEventGroupClearBits(s_eth_eg, ETH_LINK_DOWN_BIT);
            xEventGroupSetBits(s_eth_eg, ETH_LINK_UP_BIT);
            break;
        }

        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "[ETH] Link DOWN");

            xEventGroupClearBits(s_eth_eg, ETH_LINK_UP_BIT);
            xEventGroupSetBits(s_eth_eg, ETH_LINK_DOWN_BIT);
            break;

        default:
            ESP_LOGI(TAG, "[ETH] Event id=%ld", (long)id);
            break;
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *)data;
        ESP_LOGI(TAG, "[WIFI] Client connecté: " MACSTR " AID=%d",
                 MAC2STR(e->mac), e->aid);
        ESP_LOGI(TAG,
            "[DIAG_LIVE] WIFI_JOIN recovery_in_progress=%d recovery_done=%d live_failed=%d",
            s_gopro_recovery_in_progress,
            s_gopro_recovery_done,
            s_gopro_live_failed);

        s_gopro_wifi_connected = true;
    }

    if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = (wifi_event_ap_stadisconnected_t *)data;
        ESP_LOGW(TAG, "[WIFI] Client déconnecté: " MACSTR " AID=%d reason=%d",
                 MAC2STR(e->mac), e->aid, e->reason);
        ESP_LOGW(TAG,
            "[DIAG_LIVE] WIFI_LOST reason=%d recovery_in_progress=%d recovery_done=%d live_failed=%d",
            e->reason,
            s_gopro_recovery_in_progress,
            s_gopro_recovery_done,
            s_gopro_live_failed);

        s_gopro_wifi_connected = false;
        s_gopro_recovery_done = false;
        gopro_ble_mark_wifi_lost();
    }
}

static void wifi_diag_task(void *arg)
{
    while (1) {
        wifi_sta_list_t sta_list;
        esp_err_t err = esp_wifi_ap_get_sta_list(&sta_list);

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "[WIFI_DIAG] clients connectés: %d", sta_list.num);

            for (int i = 0; i < sta_list.num; i++) {
                ESP_LOGI(TAG, "[WIFI_DIAG] STA %d MAC=" MACSTR " RSSI=%d",
                         i,
                         MAC2STR(sta_list.sta[i].mac),
                         sta_list.sta[i].rssi);
            }
        } else {
            ESP_LOGW(TAG, "[WIFI_DIAG] erreur esp_wifi_ap_get_sta_list: %s",
                     esp_err_to_name(err));
        }

        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void set_static_ip(void)
{
    ESP_ERROR_CHECK(esp_netif_dhcpc_stop(s_eth_netif));

    esp_netif_ip_info_t ip = {0};

    ip.ip.addr      = ESP_IP4TOADDR(192, 168, 1, 3);
    ip.gw.addr      = ESP_IP4TOADDR(0, 0, 0, 0);
    ip.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);

    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_eth_netif, &ip));
}

static void init_ethernet(void)
{
    esp_err_t err;

    ESP_LOGI(TAG, "[ETH-P4] Initialisation Ethernet RJ45 interne ESP32-P4 / IP101GRI");
    ESP_LOGI(TAG,
             "[ETH-P4] RMII: MDC=%d MDIO=%d RST=%d REF_CLK=%d",
             P4_ETH_MDC_GPIO,
             P4_ETH_MDIO_GPIO,
             P4_ETH_PHY_RST_GPIO,
             P4_ETH_REF_CLK_GPIO);

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);

    if (s_eth_netif == NULL) {
        ESP_LOGE(TAG, "[ETH-P4] esp_netif_new() a échoué");
        abort();
    }

    /* IP statique Ethernet : modifie ici si ton réseau PC change. */
    set_static_ip();

    ESP_ERROR_CHECK(
        esp_event_handler_register(
            ETH_EVENT,
            ESP_EVENT_ANY_ID,
            on_eth_event,
            NULL
        )
    );

    /* MAC interne ESP32-P4 en RMII */
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    mac_cfg.rx_task_stack_size = 4096;

    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num = P4_ETH_MDC_GPIO;
    emac_cfg.smi_gpio.mdio_num = P4_ETH_MDIO_GPIO;
    emac_cfg.interface = EMAC_DATA_INTERFACE_RMII;

    /*
     * Sur la Waveshare P4, le PHY IP101GRI fournit le REF_CLK 50 MHz vers le P4.
     * Donc côté EMAC : clock externe en entrée sur GPIO50.
     */
    emac_cfg.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac_cfg.clock_config.rmii.clock_gpio = P4_ETH_REF_CLK_GPIO;

    /* Mapping RMII exact de la ESP32-P4-Module-DEV-KIT. */
    emac_cfg.emac_dataif_gpio.rmii.tx_en_num  = GPIO_NUM_49;
    emac_cfg.emac_dataif_gpio.rmii.txd0_num   = GPIO_NUM_34;
    emac_cfg.emac_dataif_gpio.rmii.txd1_num   = GPIO_NUM_35;
    emac_cfg.emac_dataif_gpio.rmii.crs_dv_num = GPIO_NUM_28;
    emac_cfg.emac_dataif_gpio.rmii.rxd0_num   = GPIO_NUM_29;
    emac_cfg.emac_dataif_gpio.rmii.rxd1_num   = GPIO_NUM_30;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = P4_ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = P4_ETH_PHY_RST_GPIO;

    /*
     * Le PHY de la carte est IP101GRI. Le driver générique 802.3 compile avec
     * ESP-IDF 5.5.x et suffit pour le test Link UP/IP. Si ton IDF possède un
     * driver IP101 spécifique et que le générique échoue, on pourra remplacer
     * cette ligne par esp_eth_phy_new_ip101(&phy_cfg).
     */
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);

    if (mac == NULL || phy == NULL) {
        ESP_LOGE(TAG, "[ETH-P4] Impossible de créer le MAC/PHY Ethernet interne");

        if (mac != NULL) {
            mac->del(mac);
        }

        if (phy != NULL) {
            phy->del(phy);
        }

        abort();
    }

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);

    err = esp_eth_driver_install(&eth_cfg, &s_eth_handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "[ETH-P4] Installation driver Ethernet échouée : %s",
                 esp_err_to_name(err));

        mac->del(mac);
        phy->del(phy);
        ESP_ERROR_CHECK(err);
    }

    uint8_t eth_mac[6] = {0};
    ESP_ERROR_CHECK(esp_read_mac(eth_mac, ESP_MAC_ETH));

    ESP_ERROR_CHECK(
        esp_eth_ioctl(
            s_eth_handle,
            ETH_CMD_S_MAC_ADDR,
            eth_mac
        )
    );

    ESP_LOGI(TAG,
             "[ETH-P4] MAC = %02X:%02X:%02X:%02X:%02X:%02X",
             eth_mac[0], eth_mac[1], eth_mac[2],
             eth_mac[3], eth_mac[4], eth_mac[5]);

    esp_eth_netif_glue_handle_t eth_glue =
        esp_eth_new_netif_glue(s_eth_handle);

    if (eth_glue == NULL) {
        ESP_LOGE(TAG, "[ETH-P4] esp_eth_new_netif_glue() a échoué");
        abort();
    }

    ESP_ERROR_CHECK(esp_netif_attach(s_eth_netif, eth_glue));
    ESP_ERROR_CHECK(esp_eth_start(s_eth_handle));

    ESP_LOGI(TAG,
             "[ETH-P4] Driver Ethernet RJ45 démarré, attente du lien RJ45");
}

static void init_wifi_ap(void)//Crée l'interface Wi‑Fi en mode point d'accès
{
    /* Crear netif para el AP */
    s_wifi_ap_netif = esp_netif_create_default_wifi_ap();

    /* Configurar IP estática del AP */
    esp_netif_ip_info_t ap_ip = {0};
    esp_netif_dhcps_stop(s_wifi_ap_netif);
    ap_ip.ip.addr      = esp_ip4addr_aton(WIFI_AP_IP);
    ap_ip.gw.addr      = esp_ip4addr_aton(WIFI_AP_GW);
    ap_ip.netmask.addr = esp_ip4addr_aton(WIFI_AP_NETMASK);
    esp_netif_set_ip_info(s_wifi_ap_netif, &ap_ip);
    esp_netif_dhcps_start(s_wifi_ap_netif);

    /* Inicializar WiFi */
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg = {
    .ap = {
        .ssid           = WIFI_AP_SSID,
        .ssid_len       = strlen(WIFI_AP_SSID),
        .channel        = WIFI_AP_CHANNEL,
        .password       = WIFI_AP_PASS,
        .max_connection = WIFI_AP_MAX_CONN,
        .authmode       = WIFI_AUTH_WPA2_PSK,
        .pmf_cfg = {
            .required = false,
            .capable  = false,   /* desactiva PMF completamente */
        },
    },
};

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
///esp_wifi_config_80211_tx_rate(WIFI_IF_AP, WIFI_PHY_RATE_MCS7_SGI); /* máximo throughput */

    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(40));

    esp_wifi_set_inactive_time(WIFI_IF_AP, 60);  /* keepalive más agresivo */


    ESP_LOGI(TAG, "[WIFI] AP iniciado — SSID:%s  IP:%s", WIFI_AP_SSID, WIFI_AP_IP);
}


//Quand le live a vraiment démarré, on appelle  et 
// ; doncLe live est lancé, inutile de relancer toutes les 5 secondes.
void gopro_mark_livestream_started(void)
{
    s_gopro_recovery_done = true;
    s_gopro_recovery_in_progress = false;

    ESP_LOGW(TAG, "[GOPRO] Live lancé -> arrêt des tentatives de relance");
}

void gopro_mark_livestream_failed(void)
{
    ESP_LOGW(TAG, "[GOPRO] Live échoué -> récupération nécessaire, pas de retry immédiat");

    s_gopro_recovery_done = false;
    s_gopro_recovery_in_progress = false;
    s_gopro_http_recovery_done = false;

    s_gopro_live_failed = true;

    /*
     * On attend 30 secondes avant toute nouvelle tentative.
     * Le manager devra vérifier RTMP avant de relancer.
     */
    s_next_live_attempt_ms = esp_timer_get_time() / 1000 + 30000;
}

static esp_err_t gopro_http_get_path(const char *path)
{
    char url[160];

    snprintf(url, sizeof(url), "http://192.168.4.2:8080%s", path);

    ESP_LOGW(TAG, "[GOPRO_HTTP] GET %s", url);

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 6000,
        .keep_alive_enable = false,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGW(TAG, "[GOPRO_HTTP] init failed");
        return ESP_FAIL;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    int len = esp_http_client_get_content_length(client);

    ESP_LOGW(TAG,
             "[GOPRO_HTTP] err=%s status=%d len=%d",
             esp_err_to_name(err),
             status,
             len);

    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        return err;
    }

    if (status < 200 || status >= 300) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t gopro_http_state(void)
{
    return gopro_http_get_path("/gopro/camera/state");
}

static esp_err_t gopro_http_shutter_stop(void)
{
    return gopro_http_get_path("/gopro/camera/shutter/stop");
}

static esp_err_t gopro_http_shutter_start(void)
{
    return gopro_http_get_path("/gopro/camera/shutter/start");
}
//Tâche de supervision GoPro
//tâche qui tourne en boucle toutes les 5 secondes et vérifie si la GoPro est prête à recevoir la séquence de démarrage du live.
//Si la GoPro n'est pas connectée en Wi-Fi (s_gopro_wifi_connected == false), on réinitialise s_gopro_recovery_done (pour que la séquence puisse redémarrer quand elle se reconnectera).
//Si elle est connectée en Wi-Fi, on vérifie l'état BLE :
//Si le BLE n'est pas encore connecté, on attend.
//Si le BLE est connecté mais que la GoPro n'est pas "ready" (Get Hardware Info non encore reçu), on attend.
//Si tout est prêt (gopro_ble_is_ready() == true) et que le live n'a pas encore été marqué comme démarré (!s_gopro_recovery_done), on lance gopro_ble_start_livestream().
//cette task est la base de la récupération après reset
static void gopro_manager_task(void *arg)
{
    int recovery_wait_count = 0;
    int ble_not_ready_count = 0;
    int wifi_stable_count = 0;

    ESP_LOGW(TAG, "[GOPRO] Manager démarré : surveillance WiFi GoPro + BLE");

    ESP_LOGW(TAG, "[GOPRO] Manager : attente après boot avant récupération GoPro");
    vTaskDelay(pdMS_TO_TICKS(3000));

    while (1) {
        /*
         * Cas 1 :
         * La GoPro n'est pas connectée au Wi-Fi AP de l'ESP32.
         */
        if (!s_gopro_wifi_connected) {
            wifi_stable_count = 0;

            ESP_LOGW(TAG, "[GOPRO] WiFi GoPro non connecté à l'AP ESP32");

            s_gopro_recovery_done = false;
            s_gopro_http_recovery_done = false;

            ble_not_ready_count = 0;
            recovery_wait_count++;

            /*
             * Si une relance live est déjà en cours, on ne l'annule pas
             * dès la première perte Wi-Fi. La GoPro peut quitter/rejoindre
             * l'AP pendant la transition READY -> LIVE.
             */
            if (s_gopro_recovery_in_progress && recovery_wait_count < 6) {
                ESP_LOGW(TAG, "[GOPRO] Wi-Fi perdu pendant une relance live : on attend avant de relancer");
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }

            /*
             * Si après environ 30 secondes le Wi-Fi n'est toujours pas revenu,
             * on considère que la récupération est bloquée.
             */
            if (recovery_wait_count >= 6) {
                ESP_LOGW(TAG, "[GOPRO] Relance live bloquée depuis 30s sans Wi-Fi : reset récupération");
                ESP_LOGW(TAG, "[GOPRO] Tentative Shutter OFF pour sortir d'un ancien live bloqué");

                s_gopro_recovery_in_progress = false;

                gopro_ble_force_shutter_off();

                /*
                 * Après Shutter OFF, la GoPro a besoin de temps pour quitter
                 * l'ancien état live / connection lost / network error.
                 */
                ESP_LOGW(TAG, "[GOPRO] Attente 10s après Shutter OFF avant nouvelle reconnexion Wi-Fi");
                vTaskDelay(pdMS_TO_TICKS(10000));

                ESP_LOGW(TAG, "[GOPRO] Après cooldown Shutter OFF, nouvelle demande Wi-Fi");

                gopro_ble_request_wifi_reconnect();

                recovery_wait_count = 0;

                /*
                 * On laisse la GoPro scanner/rejoindre l'AP tranquillement.
                 * Le live sera relancé dans un prochain tour du manager,
                 * seulement si le Wi-Fi est réellement revenu.
                 */
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }

            /*
             * Si le BLE est déjà revenu mais que le Wi-Fi n'est pas encore revenu,
             * on peut demander une reconnexion Wi-Fi de temps en temps.
             */
            if (gopro_ble_is_connected() && gopro_ble_is_ready()) {

            /*
            * Nettoyage UNE SEULE FOIS après boot/reset ESP32.
            *
            * But :
            * Si la GoPro était dans un ancien état live / network error,
            * on force Shutter OFF avant de lui redemander de rejoindre le Wi-Fi.
            *
            * Important :
            * On ne fait pas ça à chaque boucle, sinon on risque de couper un live.
            */
            if (!s_gopro_boot_cleanup_done) {
                ESP_LOGW(TAG, "[GOPRO] Nettoyage initial avant première reconnexion Wi-Fi");
                ESP_LOGW(TAG, "[GOPRO] Envoi Shutter OFF préventif une seule fois");

                gopro_ble_force_shutter_off();

                s_gopro_boot_cleanup_done = true;

                ESP_LOGW(TAG, "[GOPRO] Attente 20s après Shutter OFF initial");
                vTaskDelay(pdMS_TO_TICKS(20000));

                continue;
            }

            if ((recovery_wait_count % 2) == 0) {
                ESP_LOGW(TAG, "[GOPRO] Wi-Fi absent mais BLE OK");
                ESP_LOGW(TAG, "[GOPRO] Demande reconnexion Wi-Fi via BLE");

                esp_err_t err = gopro_ble_request_wifi_reconnect();

                ESP_LOGW(TAG,
                        "[GOPRO] Résultat reconnexion Wi-Fi BLE = %s",
                        esp_err_to_name(err));
            }
        }

            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        /*
         * À partir d'ici, la GoPro est connectée au Wi-Fi AP ESP32.
         */
        recovery_wait_count = 0;

        ESP_LOGI(TAG, "[GOPRO] WiFi GoPro connecté à l'AP ESP32");

        /*
         * On attend que le Wi-Fi soit stable pendant 2 tours.
         * Ça évite de relancer le live trop vite juste après une reconnexion.
         */
        wifi_stable_count++;

        if (wifi_stable_count < 3) {
            ESP_LOGW(TAG,
                     "[GOPRO] Wi-Fi revenu, attente stabilité avant relance live (%d/3)",
                     wifi_stable_count);

            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        /*
         * Cas 2 :
         * La GoPro est sur le Wi-Fi, mais BLE n'est pas prêt.
         */
        if (!gopro_ble_is_connected() || !gopro_ble_is_ready()) {
            ESP_LOGW(TAG, "[GOPRO] BLE non connecté / pas encore prêt");

            ble_not_ready_count++;

            if (ble_not_ready_count >= 6) {
                ESP_LOGW(TAG, "[GOPRO] Wi-Fi OK mais BLE bloqué depuis 30s");
                ESP_LOGW(TAG, "[GOPRO] Diagnostic récupération : BLE bloqué, test HTTP GoPro");

                if (!s_gopro_http_recovery_done) {
                    vTaskDelay(pdMS_TO_TICKS(5000));

                    ESP_LOGW(TAG, "[GOPRO] Test HTTP 1/3 : /gopro/camera/state");
                    esp_err_t state_err = gopro_http_state();
                    ESP_LOGW(TAG, "[GOPRO] Résultat HTTP state = %s", esp_err_to_name(state_err));

                    vTaskDelay(pdMS_TO_TICKS(3000));

                    ESP_LOGW(TAG, "[GOPRO] Test HTTP 2/3 : /gopro/camera/shutter/stop");
                    esp_err_t stop_err = gopro_http_shutter_stop();
                    ESP_LOGW(TAG, "[GOPRO] Résultat HTTP stop = %s", esp_err_to_name(stop_err));

                    vTaskDelay(pdMS_TO_TICKS(5000));

                    ESP_LOGW(TAG, "[GOPRO] Test HTTP 3/3 : /gopro/camera/shutter/start");
                    esp_err_t start_err = gopro_http_shutter_start();
                    ESP_LOGW(TAG, "[GOPRO] Résultat HTTP start = %s", esp_err_to_name(start_err));

                    if (state_err == ESP_OK || stop_err == ESP_OK || start_err == ESP_OK) {
                        ESP_LOGW(TAG, "[GOPRO] Au moins une commande HTTP a répondu : HTTP utilisable en secours");
                    } else {
                        ESP_LOGW(TAG, "[GOPRO] Aucune commande HTTP n'a répondu correctement");
                        ESP_LOGW(TAG, "[GOPRO] Conclusion probable : GoPro en mode connection lost, API HTTP indisponible");
                    }

                    s_gopro_http_recovery_done = true;
                } else {
                    ESP_LOGW(TAG, "[GOPRO] Diagnostic HTTP déjà fait, on n'insiste pas");
                }

                ble_not_ready_count = 0;
            }

            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        /*
         * Cas 3 :
         * Wi-Fi OK + BLE OK + GoPro ready.
         * Là on utilise la séquence normale BLE.
         */
        ble_not_ready_count = 0;

        ESP_LOGI(TAG, "[GOPRO] BLE connecté + GoPro ready");

        if (!s_gopro_recovery_done && !s_gopro_recovery_in_progress) {

            /*
             * Si on a eu un échec live récent, on respecte le délai
             * avant de relancer.
             */
            if (s_gopro_live_failed) {
                int64_t now_ms = esp_timer_get_time() / 1000;

                if (now_ms < s_next_live_attempt_ms) {
                    ESP_LOGW(TAG,
                             "[GOPRO] Ancien échec live : attente avant nouvelle tentative (%lld ms restants)",
                             (long long)(s_next_live_attempt_ms - now_ms));

                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }

                ESP_LOGW(TAG, "[GOPRO] Ancien échec live : on vérifie les serveurs vidéo avant de retenter");
            }

            if (!(xEventGroupGetBits(s_eth_eg) & ETH_LINK_UP_BIT)) {
                ESP_LOGW(TAG,
                        "[GOPRO] Ethernet indisponible : RTSP et live reportés");

                s_gopro_recovery_done = false;
                s_gopro_recovery_in_progress = false;

                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }

            if (!rtmp_ingest_is_ready()) {

                ESP_LOGW(TAG,
                        "[GOPRO] Serveur RTMP local pas encore prêt : live reporté");

                s_gopro_recovery_done = false;
                s_gopro_recovery_in_progress = false;

                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }

            /*
             * Shutter OFF uniquement après un vrai échec live.
             * Pas à chaque relance, sinon on coupe le live juste après l'avoir lancé.
             */
            if (s_gopro_live_failed) {
                ESP_LOGW(TAG, "[GOPRO] Ancien échec live : nettoyage Shutter OFF avant retry");

                gopro_ble_force_shutter_off();

                vTaskDelay(pdMS_TO_TICKS(5000));

                ESP_LOGW(TAG, "[GOPRO] Nettoyage terminé après ancien échec");
            }

            ESP_LOGW(TAG, "[GOPRO] Tentative relance live après reset");
            ESP_LOGW(TAG, "[GOPRO] Relance SetLivestreamMode sans couper le live en cours");

            s_gopro_live_failed = false;
            s_gopro_recovery_in_progress = true;

            esp_err_t err = gopro_ble_start_livestream();

            if (err == ESP_OK) {
                ESP_LOGW(TAG, "[GOPRO] Configuration livestream envoyée, attente du vrai démarrage");
            } else {
                ESP_LOGW(TAG,
                         "[GOPRO] Relance live impossible pour l'instant: %s",
                         esp_err_to_name(err));

                s_gopro_recovery_in_progress = false;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
/* ================================================================== */
/*  Tarea principal de gestión del ciclo LP                            */
/* ================================================================== */
static void lp_manager_task(void *arg)//Tâche de gestion Low-Power
//Appelée depuis app_main, elle attend d'abord le lien Ethernet avec un timeout
//Une fois le lien établi, elle lance le serveur RTSP, le serveur HTTP et la tâche gopro_manager_task.
//Ensuite, elle boucle indéfiniment :

//Si en mode continu, elle surveille juste si le lien Ethernet tombe (elle pourrait récupérer, mais actuellement elle ne fait que vider le bit).

//Si en mode low-power (non continu), elle vérifie si le temps d'inactivité ou le temps d'éveil max est dépassé, et appelle go_to_sleep().

//Séparation des responsabilités : cette tâche orchestre l'ensemble du cycle de vie de l'appareil.
{
    static bool gopro_task_started = false;

    /* 1. Esperar link Ethernet (con timeout) */
    ESP_LOGI(TAG, "[LP] Esperando link ETH (timeout %lus)...",
             (unsigned long)LP.link_timeout_s);

    EventBits_t bits = xEventGroupWaitBits(
        s_eth_eg,
        ETH_LINK_UP_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(LP.link_timeout_s * 1000)
    );

    if (!(bits & ETH_LINK_UP_BIT)) {
        ESP_LOGW(TAG,
                "[LP] Aucun lien Ethernet après %lus",
                (unsigned long)LP.link_timeout_s);

        if (!LP.continuous) {
            go_to_sleep("link_timeout");

            /* Sécurité : ne jamais continuer après la demande de sommeil. */
            vTaskDelete(NULL);
            return;
        }

        /*
        * En mode continu, on attend réellement le lien.
        * RTSP, HTTP et gestionnaire GoPro ne démarrent pas avant Link UP.
        */
        ESP_LOGW(TAG,
                "[LP] Mode continu : attente réelle du lien Ethernet");

        bits = xEventGroupWaitBits(
            s_eth_eg,
            ETH_LINK_UP_BIT,
            pdFALSE,
            pdFALSE,
            portMAX_DELAY
        );
    }

    ESP_LOGI(TAG,
            "[LP] Lien Ethernet réellement actif après %lds",
            (long)awake_seconds());

    /* 2. L'IP Ethernet est prête : démarrer RTSP sur cette adresse. */
    esp_netif_ip_info_t eth_ip;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(s_eth_netif, &eth_ip));

    ESP_LOGI(TAG, "[ETH_IP] IP=" IPSTR " GW=" IPSTR " MASK=" IPSTR,
             IP2STR(&eth_ip.ip),
             IP2STR(&eth_ip.gw),
             IP2STR(&eth_ip.netmask));

    char eth_ip_str[16];
    snprintf(eth_ip_str,
             sizeof(eth_ip_str),
             IPSTR,
             IP2STR(&eth_ip.ip));

    rtsp_bridge_start(eth_ip_str);

    esp_netif_ip_info_t ap_ip;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(s_wifi_ap_netif, &ap_ip));
    ESP_LOGI(TAG, "[AP_IP] IP=" IPSTR " GW=" IPSTR " MASK=" IPSTR,
             IP2STR(&ap_ip.ip),
             IP2STR(&ap_ip.gw),
             IP2STR(&ap_ip.netmask));

    ESP_LOGW(TAG,
             "[VIDEO] Entrée GoPro : rtmp://" WIFI_AP_IP ":%u/live/test",
             (unsigned)LOCAL_RTMP_PORT);
    ESP_LOGW(TAG,
            "[VIDEO] Sortie VLC   : rtsp://%s:8554/stream",
            eth_ip_str);

    s_http_srv = start_webserver();

    if (!gopro_task_started) {
        xTaskCreate(gopro_manager_task, "gopro_mgr", 6144, NULL, 4, NULL);
        gopro_task_started = true;
    }

    /*
     * 3. Boucle de surveillance.
     * En mode continu, si Ethernet tombe, on NE fait PAS esp_restart().
     * On laisse le Wi-Fi AP et les serveurs actifs pendant la reconnexion Ethernet.
     */
    while (1) {
        if (LP.continuous) {
            if (xEventGroupGetBits(s_eth_eg) & ETH_LINK_DOWN_BIT) {
                ESP_LOGW(TAG, "[LP] Link caido en modo continuo — récupération sans reset complet");

                xEventGroupClearBits(s_eth_eg, ETH_LINK_DOWN_BIT);
                s_last_request_s = awake_seconds();
            }

            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /*
         * Mode low-power d'origine :
         * dormir si pas de requête HTTP depuis trop longtemps.
         */
        int32_t now = awake_seconds();

        if (s_active_requests == 0 &&
            (now - s_last_request_s) >= (int32_t)LP.idle_timeout_s) {
            go_to_sleep("idle_timeout");
        }

        if (now >= (int32_t)LP.max_awake_s) {
            go_to_sleep("max_awake");
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}




/* ================================================================== */
/*  app_main                                                            */
/* ================================================================== */
void app_main(void)
{
    s_boot_us = esp_timer_get_time();
    rtc.boot_count++;

    esp_sleep_wakeup_cause_t wakeup = esp_sleep_get_wakeup_cause();
    const char *wakeup_str =
        wakeup == ESP_SLEEP_WAKEUP_TIMER    ? "TIMER"    :
        wakeup == ESP_SLEEP_WAKEUP_UNDEFINED? "POWER_ON" : "OTHER";
    ESP_LOGI(TAG, "============================================");
    ESP_LOGI(TAG, "Boot #%lu | wakeup: %s (%d)",
             (unsigned long)rtc.boot_count, wakeup_str, (int)wakeup);
    ESP_LOGI(TAG, "Modo: %s", LP.continuous ? "CONTINUO (sin sleep)" : "LOW POWER");
    ESP_LOGI(TAG, "Sleep config: dormido=%lus  idle=%lus  max_awake=%lus",
             (unsigned long)LP.sleep_duration_s,
             (unsigned long)LP.idle_timeout_s,
             (unsigned long)LP.max_awake_s);
    ESP_LOGI(TAG, "============================================");

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));

    s_sensor_mutex = xSemaphoreCreateMutex();
    s_eth_eg       = xEventGroupCreate();
    configASSERT(s_sensor_mutex);
    configASSERT(s_eth_eg);

    /* Si hay datos previos en RTC memory, usarlos como valores iniciales
     * para que el servidor pueda responder inmediatamente mientras lee */
    if (rtc.boot_count > 1) {
        s_aht_temp  = rtc.last_aht_temp;
        s_aht_hum   = rtc.last_aht_hum;
        s_bmp_temp  = rtc.last_bmp_temp;
        s_bmp_press = rtc.last_bmp_press;
        s_aht20_ok  = rtc.last_aht_valid;
        s_bmp280_ok = rtc.last_bmp_valid;
    }
    init_ethernet();

    ESP_LOGI(TAG, "[P4] Wi-Fi/BLE passent par ESP32-C6 + ESP-Hosted / esp_wifi_remote");

    init_wifi_ap();

    /* La GoPro publiera directement sur l'adresse AP locale. */
    ESP_ERROR_CHECK(rtmp_ingest_start(LOCAL_RTMP_PORT));

    xTaskCreate(
        wifi_diag_task,
        "wifi_diag",
        4096,
        NULL,
        3,
        NULL
    );

/* Capteurs toujours désactivés pour le moment */
init_sensors();

ESP_ERROR_CHECK(gopro_ble_init());

/* Gestionnaire normal BLE/Wi-Fi/live. */
xTaskCreate(
    lp_manager_task,
    "lp_mgr",
    4096,
    NULL,
    5,
    NULL
);

  
}