//includes
#include "gopro_ble.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_http_client.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_uuid.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"

#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"
#include "host/ble_gatt.h"
#include "os/os_mbuf.h"
#include "sdkconfig.h"

/*
 * Séquence officielle utilisée pour lancer un live automatiquement :
 *
 * 1) Connexion BLE à la GoPro
 * 2) Pairing / sécurité BLE
 * 3) Découverte des services et caractéristiques :
 *    - GP-0072 : Command Write
 *    - GP-0073 : Command Response Notify
 *    - GP-0076 : Query Write
 *    - GP-0077 : Query Response Notify
 *    - GP-0091 : Network Command Write
 *    - GP-0092 : Network Response Notify
 *
 * 4) Connexion de la GoPro au Wi-Fi de l’ESP32 via GP-0091/GP-0092
 * 5) Envoi de SetLivestreamMode sur GP-0072
 * 6) Polling de GetLivestreamStatus sur GP-0076 jusqu’à READY
 * 7) Envoi de SetCameraControl EXTERNAL
 * 8) Envoi de SetShutter ON
 */

#define GOPRO_RTMP_URL "rtmp://192.168.4.1:1935/live/test"

#define GOPRO_PAIRING_FEATURE_ID       0x03
#define GOPRO_PAIRING_FINISH_ACTION    0x01
#define GOPRO_PAIRING_FINISH_RSP       0x81
#define GOPRO_THIRD_PARTY_CLIENT_INFO_ACTION 0x50

#define GOPRO_LIVE_MIN_BITRATE       2500
#define GOPRO_LIVE_MAX_BITRATE       6000
#define GOPRO_LIVE_START_BITRATE     4000
#define GOPRO_LIVE_WINDOW_SIZE_720   7
#define GOPRO_LIVE_LENS_WIDE         0

#define GOPRO_LIVE_CMD_FEATURE_ID        0xF1
#define GOPRO_LIVE_STATUS_FEATURE_ID     0xF5

#define GOPRO_LIVE_SET_MODE_ACTION       0x79
#define GOPRO_LIVE_SET_MODE_RSP          0xF9

#define GOPRO_LIVE_GET_STATUS_ACTION     0x74
#define GOPRO_LIVE_GET_STATUS_RSP        0xF4
#define GOPRO_LIVE_STATUS_NOTIF          0xF5

#define GOPRO_CAMERA_CONTROL_ACTION      0x69
#define GOPRO_CAMERA_CONTROL_RSP         0xE9
#define GOPRO_CAMERA_CONTROL_EXTERNAL    0x02

//#define GOPRO_PRESS_BUTTON_ACTION     0x1B
//#define GOPRO_BUTTON_SHUTTER          0x00
//#define GOPRO_BUTTON_SHORT_PRESS      0x00

#define GOPRO_BLE_SM_PEER_REPEATED 0x0509  // 1289 : pairing/security redemandé trop vite

static int s_last_security_fail_status = 0;
static int s_security_repeated_count = 0;

//shutter on 
#define GOPRO_SHUTTER_ACTION      0x01
#define GOPRO_SHUTTER_RSP         0x81
#define GOPRO_SHUTTER_ON          0x01
#define GOPRO_SHUTTER_OFF         0x00

/* ESP-IDF / NimBLE : parfois non déclaré dans le header */
void ble_store_config_init(void);

static const char *TAG = "GOPRO_BLE";

/*
 * Service BLE Open GoPro :
 * UUID 16 bits : 0xFEA6
 */
#define GOPRO_SERVICE_UUID16 0xFEA6

static const ble_uuid128_t UUID_GP_COMMAND =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x72, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_RESPONSE =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x73, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_NET_SERVICE =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x90, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_NET_COMMAND =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x91, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_NET_RESPONSE =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x92, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_QUERY =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x76, 0x00, 0xf9, 0xb5);

static const ble_uuid128_t UUID_GP_QUERY_RESPONSE =
    BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90,
                     0xe3, 0x11, 0x8d, 0xaa, 0x77, 0x00, 0xf9, 0xb5);
//variables globales
static bool s_ble_connected = false;
static bool s_gopro_found = false;
static bool s_connecting = false;
static bool s_ble_initialized = false;
static bool s_connect_new_sent = false;
static bool s_pairing_finish_sent = false;
static bool s_pairing_finish_done = false;
static bool s_third_party_info_done = false;
static bool s_third_party_info_sent = false;

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;

static uint16_t s_gopro_svc_start = 0;
static uint16_t s_gopro_svc_end   = 0;

/*
 * UUID des caractéristiques OpenGoPro.
 *
 * GP-0072 : commandes principales vers la GoPro
 * GP-0073 : réponses aux commandes principales
 * GP-0076 : requêtes / queries vers la GoPro
 * GP-0077 : réponses aux queries
 * GP-0091 : commandes réseau Wi-Fi
 * GP-0092 : réponses réseau Wi-Fi
 */
//handles ne sont pas les UUID eux-mêmes. Ce sont les numéros locaux découverts pendant la connexion BLE.
static uint16_t s_cmd_handle      = 0;  // GP-0072 write
static uint16_t s_rsp_handle      = 0;  // GP-0073 notify
static uint16_t s_rsp_cccd_handle = 0; // CCCD de GP-0073
static uint16_t s_net_cmd_handle      = 0;  // GP-0091 write
static uint16_t s_net_rsp_handle      = 0;  // GP-0092 notify
static uint16_t s_net_rsp_cccd_handle = 0;  // CCCD de GP-0092
static uint16_t s_query_handle      = 0;  // GP-0076 write
static uint16_t s_query_rsp_handle  = 0;  // GP-0077 notify
static uint16_t s_query_rsp_cccd_handle = 0;

static bool s_query_notify_enabled = false;
static bool s_net_notify_enabled = false;
static bool s_get_ap_entries_sent = false;
static int s_last_scan_id = -1;
static int s_last_total_entries = 0;

static bool s_camera_control_sent = false;
static bool s_shutter_on_pending = false;

static bool s_livestream_mode_sent = false;
static bool s_livestream_status_sent = false;
static bool s_livestream_ready = false;



static bool s_notify_enabled = false;
static bool s_hw_info_sent = false;
static bool s_gopro_ready = false;
static bool s_wifi_scan_sent = false;
static int s_livestream_status_poll_count = 0;
static bool s_wifi_connection_done = false;

static bool s_shutter_on_sent = false;
static bool s_shutter_off_pending = false;
static int s_livestream_state = -1;

static uint8_t s_net_rx_buf[512];
static size_t s_net_rx_len = 0;
static size_t s_net_rx_expected_len = 0;
static bool s_net_rx_in_progress = false;
static uint8_t s_query_rx_buf[512];
static size_t s_query_rx_len = 0;
static size_t s_query_rx_expected_len = 0;
static bool s_query_rx_in_progress = false;

static int64_t s_diag_connectnew_ms = 0;
static int64_t s_diag_setmode_ms = 0;
static int64_t s_diag_shutter_on_ms = 0;
static int64_t s_diag_last_streaming_ms = 0;


static bool s_security_requested = false;
static bool s_security_ok = false;

static uint8_t s_own_addr_type;
static ble_addr_t s_gopro_addr;


static int s_connect_fail_count = 0;
static int64_t s_last_connect_attempt_ms = -100000;

//prototypes
static void gopro_ble_start_scan(void); //lance un scan BLE. Elle cherche une annonce avec le service GoPro 0xFEA6
static void gopro_subscribe_response(void);//activer les notifications sur GP-0073
static void gopro_send_get_hardware_info(void);//sert à vérifier que la GoPro répond vraiment. La doc OpenGoPro indique que Get Hardware Info est une commande BLE TLV 0x3C qui renvoie le modèle, firmware, numéro de série, SSID AP, etc.
static void gopro_request_security(void);//Une fois connectée, la GoPro demande une connexion sécurisée// demande l’appairage BLE
static void gopro_log_security_state(const char *where);//affiche encrypted / bonded / key_size
static void gopro_subscribe_network_response(void);//activer les notifications sur GP-0092
static void gopro_send_network_start_scan(void);//Scanne les réseaux Wi-Fi autour de toi
static void gopro_try_start_wifi_scan(void);
static void gopro_send_get_ap_entries(uint8_t scan_id, uint8_t start_index, uint8_t max_entries);//demander à la GoPro la liste des réseaux trouvés
static void gopro_send_connect_new_ap(void);//Connecter la GoPro au Wi-Fi ESP32
static bool buffer_contains_text(const uint8_t *buf, int len, const char *text);
static void gopro_handle_full_network_message(const uint8_t *data, size_t len);//Reconstruction des messages longs coté réception
static esp_err_t gopro_send_set_livestream_mode(void);//
static esp_err_t gopro_send_shutter_on(void);
static void gopro_subscribe_query_response(void);//activer les notifications sur GP-0077
static esp_err_t gopro_send_get_livestream_status(void);
static void gopro_livestream_status_poll_task(void *arg);
static esp_err_t gopro_send_set_camera_control_external(void);
static void gopro_delayed_subscribe_query_task(void *arg);
static void gopro_handle_full_query_message(const uint8_t *data, size_t len);
static esp_err_t gopro_send_get_diag_statuses(void);
static void gopro_send_pairing_finish(void);
static void gopro_delayed_start_after_ready_task(void *arg);
static void gopro_reset_livestream_state(void);//fonction de reset d’état livestream
static void gopro_send_third_party_client_info(void);
static void gopro_check_status_after_shutter_task(void *arg);

static uint16_t s_net_svc_start = 0;
static uint16_t s_net_svc_end   = 0;

typedef enum {
    DISC_CHR_NONE = 0,
    DISC_CHR_CONTROL,
    DISC_CHR_NETWORK
} gopro_disc_stage_t;

static gopro_disc_stage_t s_disc_stage = DISC_CHR_NONE;

//lié à gopro_ble_start_scan()//vérifie si l’annonce BLE contient le service GoPro
static bool adv_has_gopro_service(const struct ble_hs_adv_fields *fields)
{
    for (int i = 0; i < fields->num_uuids16; i++) {
        if (fields->uuids16[i].value == GOPRO_SERVICE_UUID16) {
            return true;
        }
    }

    return false;
}
//lié à gopro_ble_start_scan()//vérifie si le nom contient GoPro
static bool adv_name_contains_gopro(const struct ble_hs_adv_fields *fields)
{
    if (fields->name == NULL || fields->name_len == 0) {
        return false;
    }

    char name[64] = {0};
    int len = fields->name_len;

    if (len >= (int)sizeof(name)) {
        len = sizeof(name) - 1;
    }

    memcpy(name, fields->name, len);
    name[len] = '\0';

    return strstr(name, "GoPro") != NULL || strstr(name, "GOPRO") != NULL;
}
//lié à gopro_ble_start_scan()// affiche le nom si disponible
static void print_adv_name(const struct ble_hs_adv_fields *fields)
{
    if (fields->name != NULL && fields->name_len > 0) {
        char name[64] = {0};
        int len = fields->name_len;

        if (len >= (int)sizeof(name)) {
            len = sizeof(name) - 1;
        }

        memcpy(name, fields->name, len);
        name[len] = '\0';

        ESP_LOGI(TAG, "Nom BLE trouvé : %s", name);
    }
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}
//lié à gopro_ble_start_scan()//vérifie si l’annonce permet une connexion
static bool adv_is_connectable(uint8_t event_type)
{
    /*
     * Dans cette version NimBLE/ESP-IDF, on garde seulement ADV_IND.
     * C'est le type d'annonce connectable classique.
     */
    if (event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND) {
        return true;
    }

    return false;
}

static void gopro_reset_livestream_state(void)
{
    ESP_LOGW(TAG, "Reset état livestream interne");

    s_livestream_mode_sent = false;
    s_livestream_status_sent = false;
    s_livestream_ready = false;
    s_livestream_status_poll_count = 0;

    s_camera_control_sent = false;
    s_shutter_on_pending = false;
    s_shutter_off_pending = false;
    s_shutter_on_sent = false;
}
//découvrir toutes les carctéristiques gp-0072---gp00-92 c'est la que le code rempli les handles
static int gopro_on_chr_discovered(uint16_t conn_handle,
                                   const struct ble_gatt_error *error,
                                   const struct ble_gatt_chr *chr,
                                   void *arg)
{
    if (error->status == BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Découverte caractéristiques terminée stage=%d", s_disc_stage);

        if (s_disc_stage == DISC_CHR_CONTROL) {
            ESP_LOGW(TAG, "GP-0072 command handle = %d", s_cmd_handle);
            ESP_LOGW(TAG, "GP-0073 response handle = %d", s_rsp_handle);

            /*
             * Maintenant qu'on a fini FEA6, on lance la découverte
             * du service réseau GP-0090 si on l'a trouvé.
             */
            if (s_net_svc_start != 0 && s_net_svc_end != 0) {
                ESP_LOGW(TAG, "Découverte caractéristiques du service GP-0090 NETWORK...");

                s_disc_stage = DISC_CHR_NETWORK;

                int rc = ble_gattc_disc_all_chrs(
                    conn_handle,
                    s_net_svc_start,
                    s_net_svc_end,
                    gopro_on_chr_discovered,
                    NULL
                );

                if (rc != 0) {
                    ESP_LOGE(TAG, "Erreur disc chrs GP-0090 rc=%d", rc);
                }

                return 0;
            }

            ESP_LOGW(TAG, "Service GP-0090 non trouvé, impossible de gérer le Wi-Fi GoPro");
            s_disc_stage = DISC_CHR_NONE;

            if (s_cmd_handle != 0 && s_rsp_handle != 0) {
                gopro_subscribe_response();
            }

            return 0;
        }

        if (s_disc_stage == DISC_CHR_NETWORK) {
            ESP_LOGW(TAG, "GP-0091 network command handle = %d", s_net_cmd_handle);
            ESP_LOGW(TAG, "GP-0092 network response handle = %d", s_net_rsp_handle);

            s_disc_stage = DISC_CHR_NONE;

            if (s_cmd_handle != 0 && s_rsp_handle != 0) {
                ESP_LOGW(TAG, "GATT contrôle OK : GP-0072/GP-0073 trouvés");
                gopro_subscribe_response();
            } else {
                ESP_LOGW(TAG, "GATT contrôle incomplet : GP-0072 ou GP-0073 manquant");
            }
            if (s_net_cmd_handle != 0 && s_net_rsp_handle != 0) {
                ESP_LOGW(TAG, "GATT réseau OK : GP-0091/GP-0092 trouvés");
                gopro_subscribe_network_response(); //pour s'abonner
            } else {
                ESP_LOGW(TAG, "GATT réseau incomplet : GP-0091 ou GP-0092 manquant");
            }
            if (s_query_handle != 0 && s_query_rsp_handle != 0) {
                ESP_LOGW(TAG, "GATT query OK : GP-0076/GP-0077 trouvés");

                xTaskCreate(
                    gopro_delayed_subscribe_query_task,
                    "gopro_q_sub",
                    4096,
                    NULL,
                    5,
                    NULL
                );
            } else {
                ESP_LOGW(TAG, "GATT query incomplet : GP-0076 ou GP-0077 manquant");
            }

            return 0;
        }

        return 0;
    }

    if (error->status != 0) {
    ESP_LOGW(TAG, "Erreur découverte caractéristiques status=%d", error->status);
    return 0;
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_COMMAND.u) == 0) {
    s_cmd_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0072 COMMAND val_handle=%d", s_cmd_handle);
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_RESPONSE.u) == 0) {
    s_rsp_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0073 RESPONSE val_handle=%d", s_rsp_handle);
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_QUERY.u) == 0) {
    s_query_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0076 QUERY val_handle=%d", s_query_handle);
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_QUERY_RESPONSE.u) == 0) {
    s_query_rsp_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0077 QUERY RESPONSE val_handle=%d", s_query_rsp_handle);
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_NET_COMMAND.u) == 0) {
    s_net_cmd_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0091 NETWORK COMMAND val_handle=%d", s_net_cmd_handle);
}

if (ble_uuid_cmp(&chr->uuid.u, &UUID_GP_NET_RESPONSE.u) == 0) {
    s_net_rsp_handle = chr->val_handle;
    ESP_LOGW(TAG, "Trouvé GP-0092 NETWORK RESPONSE val_handle=%d", s_net_rsp_handle);
}

    return 0;
}
//chercher le service principal FEA6
//chercher le service réseau GP-0090
//mémoriser leurs bornes start_handle / end_handle
static int gopro_on_service_discovered(uint16_t conn_handle,
                                       const struct ble_gatt_error *error,
                                       const struct ble_gatt_svc *service,
                                       void *arg)
{
    if (error->status == BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Découverte services terminée");
        ESP_LOGW(TAG, "Service FEA6 control: start=%d end=%d",
            s_gopro_svc_start, s_gopro_svc_end);

        ESP_LOGW(TAG, "Service GP-0090 network: start=%d end=%d",
            s_net_svc_start, s_net_svc_end);

        if (s_gopro_svc_start != 0 && s_gopro_svc_end != 0) {
            ESP_LOGW(TAG, "Découverte caractéristiques du service FEA6...");

            s_disc_stage = DISC_CHR_CONTROL;
            
            int rc = ble_gattc_disc_all_chrs(
                conn_handle,
                s_gopro_svc_start,
                s_gopro_svc_end,
                gopro_on_chr_discovered,
                NULL
            );
            if (rc != 0) {
                ESP_LOGE(TAG, "Erreur disc chrs FEA6 rc=%d", rc);
            }
        } else {
             ESP_LOGW(TAG, "Service FEA6 non trouvé");
        }
            return 0;
    }




    if (error->status != 0) {
        ESP_LOGW(TAG, "Erreur découverte services status=%d", error->status);
        return 0;
    }
    
    if (ble_uuid_cmp(&service->uuid.u, BLE_UUID16_DECLARE(GOPRO_SERVICE_UUID16)) == 0) {
    s_gopro_svc_start = service->start_handle;
    s_gopro_svc_end   = service->end_handle;

    ESP_LOGW(TAG, "Trouvé service GoPro FEA6 start=%d end=%d",
             s_gopro_svc_start, s_gopro_svc_end);
}

if (ble_uuid_cmp(&service->uuid.u, &UUID_GP_NET_SERVICE.u) == 0) {
    s_net_svc_start = service->start_handle;
    s_net_svc_end   = service->end_handle;

    ESP_LOGW(TAG, "Trouvé service GoPro GP-0090 NETWORK start=%d end=%d",
             s_net_svc_start, s_net_svc_end);
}


    return 0;
}

static void dump_hex(const char *prefix, const uint8_t *data, int len)
{
    char line[256];
    int pos = 0;

    pos += snprintf(line + pos, sizeof(line) - pos, "%s len=%d data=", prefix, len);

    for (int i = 0; i < len && pos < (int)sizeof(line) - 4; i++) {
        pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", data[i]);
    }

    ESP_LOGW(TAG, "%s", line);
}

static int gopro_on_write_done(uint16_t conn_handle,
                               const struct ble_gatt_error *error,
                               struct ble_gatt_attr *attr,
                               void *arg)
{
    if (error->status == 0) {
        ESP_LOGW(TAG, "Écriture BLE OK");
    } else {
        ESP_LOGW(TAG, "Écriture BLE erreur status=%d", error->status);
    }

    return 0;
}
//Reconstruction des messages longs
static esp_err_t gopro_write_packetized(uint16_t handle,
                                        const uint8_t *payload,
                                        size_t payload_len,
                                        const char *label)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "%s impossible : pas connecté", label);
        return ESP_ERR_INVALID_STATE;
    }

    if (handle == 0) {
        ESP_LOGW(TAG, "%s impossible : handle invalide", label);
        return ESP_ERR_INVALID_ARG;
    }

    if (payload == NULL || payload_len == 0) {
        ESP_LOGW(TAG, "%s impossible : payload vide", label);
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t packet[20];
    int rc;

    /*
     * Cas simple : message <= 19 octets.
     * Format :
     * [longueur] [payload...]
     *
     * Exemple :
     * payload = 02 02
     * envoyé  = 02 02 02
     */
    if (payload_len <= 19) {
        packet[0] = (uint8_t)payload_len;
        memcpy(&packet[1], payload, payload_len);

        ESP_LOGW(TAG, "%s : envoi paquet unique", label);
        dump_hex("TX packetized single", packet, payload_len + 1);

        rc = ble_gattc_write_flat(
            s_conn_handle,
            handle,
            packet,
            payload_len + 1,
            gopro_on_write_done,
            NULL
        );

        if (rc != 0) {
            ESP_LOGE(TAG, "%s : erreur write single rc=%d", label, rc);
            return ESP_FAIL;
        }

        return ESP_OK;
    }

    /*
     * Cas message long.
     * Premier paquet :
     * [0x20 + longueur haute] [longueur basse] [18 premiers octets]
     *
     * Pour notre message de 29 octets :
     * header = 20 1D
     */
    size_t offset = 0;
    size_t first_len = payload_len;

    if (first_len > 18) {
        first_len = 18;
    }

    packet[0] = 0x20 | ((payload_len >> 8) & 0x1F);
    packet[1] = payload_len & 0xFF;
    memcpy(&packet[2], payload, first_len);

    ESP_LOGW(TAG, "%s : envoi premier paquet long", label);
    dump_hex("TX packetized first", packet, first_len + 2);

    rc = ble_gattc_write_flat(
        s_conn_handle,
        handle,
        packet,
        first_len + 2,
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "%s : erreur write first rc=%d", label, rc);
        return ESP_FAIL;
    }

    offset += first_len;
    vTaskDelay(pdMS_TO_TICKS(50));

    /*
     * Paquets suivants :
     * [0x80 + numéro de continuation] [jusqu'à 19 octets de payload]
     */
    uint8_t cont_index = 0;

    while (offset < payload_len) {
        size_t chunk_len = payload_len - offset;

        if (chunk_len > 19) {
            chunk_len = 19;
        }

        packet[0] = 0x80 | (cont_index & 0x7F);
        memcpy(&packet[1], &payload[offset], chunk_len);

        ESP_LOGW(TAG, "%s : envoi paquet continuation %u", label, cont_index);
        dump_hex("TX packetized cont", packet, chunk_len + 1);

        rc = ble_gattc_write_flat(
            s_conn_handle,
            handle,
            packet,
            chunk_len + 1,
            gopro_on_write_done,
            NULL
        );

        if (rc != 0) {
            ESP_LOGE(TAG, "%s : erreur write cont rc=%d", label, rc);
            return ESP_FAIL;
        }

        offset += chunk_len;
        cont_index++;

        vTaskDelay(pdMS_TO_TICKS(50));
    }

    return ESP_OK;
}

static void gopro_send_get_hardware_info(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible Get Hardware Info : pas connecté");
        return;
    }

    if (s_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible Get Hardware Info : GP-0072 introuvable");
        return;
    }

    if (!s_notify_enabled) {
        ESP_LOGW(TAG, "Impossible Get Hardware Info : notifications GP-0073 pas encore actives");
        return;
    }

    if (s_hw_info_sent) {
        ESP_LOGW(TAG, "Get Hardware Info déjà envoyé");
        return;
    }

    /*
     * Open GoPro BLE TLV command:
     * 0x01 = longueur / header simple
     * 0x3C = Get Hardware Info
     */
    uint8_t cmd[] = {0x01, 0x3C};

    ESP_LOGW(TAG, "Envoi Get Hardware Info sur GP-0072...");
    dump_hex("TX GP-0072", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur ble_gattc_write_flat GetHardwareInfo rc=%d", rc);
    } else {
        s_hw_info_sent = true;
    }
}

static void gopro_subscribe_response(void)//activer les notifications sur GP-0073
{
    if (!s_security_ok) {
    ESP_LOGW(TAG, "Impossible subscribe : sécurité BLE pas encore OK");
    return;
    }   
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible subscribe : pas connecté");
        return;
    }

    if (s_rsp_handle == 0) {
        ESP_LOGW(TAG, "Impossible subscribe : GP-0073 introuvable");
        return;
    }

    /*
     * Dans ton log :
     * GP-0073 val_handle = 58
     * Le CCCD est généralement juste après la value handle, donc 59.
     */
    s_rsp_cccd_handle = s_rsp_handle + 1;

    uint8_t notify_on[] = {0x01, 0x00};

    ESP_LOGW(TAG, "Activation notifications GP-0073...");
    ESP_LOGW(TAG, "GP-0073 value handle=%d, CCCD estimé=%d",
             s_rsp_handle, s_rsp_cccd_handle);

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_rsp_cccd_handle,
        notify_on,
        sizeof(notify_on),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur activation notification rc=%d", rc);
    } else {
        s_notify_enabled = true;

        /*
         * On attend un tout petit peu que l'abonnement soit pris en compte.
         */
        vTaskDelay(pdMS_TO_TICKS(200));

        gopro_send_get_hardware_info();
    }
}

static void gopro_subscribe_network_response(void)//activer les notifications sur GP-0092
{
    if (!s_security_ok) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0092 : sécurité BLE pas encore OK");
        return;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0092 : pas connecté");
        return;
    }

    if (s_net_rsp_handle == 0) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0092 : handle introuvable");
        return;
    }

    /*
     * GP-0092 = Network Management Response.
     * C'est la characteristic sur laquelle la GoPro renverra les réponses
     * aux commandes réseau envoyées sur GP-0091.
     *
     * Comme pour GP-0073, on active le CCCD.
     * Dans ton log, GP-0092 val_handle = 84.
     * Donc le CCCD devrait probablement être 85.
     */
    s_net_rsp_cccd_handle = s_net_rsp_handle + 1;

    uint8_t notify_on[] = {0x01, 0x00};

    ESP_LOGW(TAG, "Activation notifications GP-0092...");
    ESP_LOGW(TAG, "GP-0092 value handle=%d, CCCD estimé=%d",
             s_net_rsp_handle, s_net_rsp_cccd_handle);

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_net_rsp_cccd_handle,
        notify_on,
        sizeof(notify_on),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur activation notifications GP-0092 rc=%d", rc);
    } else {
        s_net_notify_enabled = true;
        ESP_LOGW(TAG, "Notifications GP-0092 activées");
    }
}

static void gopro_try_start_wifi_scan(void)
{
    if (s_wifi_connection_done) {
        ESP_LOGW(TAG, "Scan Wi-Fi ignoré : GoPro déjà connectée");
        return;
    }

    if (!s_gopro_ready) {//vérifier que la GoPro répond vraiment.
        ESP_LOGW(TAG, "Scan Wi-Fi non lancé : GoPro pas encore ready");
        return;
    }

    if (!s_net_notify_enabled) {
        ESP_LOGW(TAG, "Scan Wi-Fi non lancé : notifications GP-0092 pas encore actives");
        return;
    }

    if (s_net_cmd_handle == 0) {
        ESP_LOGW(TAG, "Scan Wi-Fi non lancé : GP-0091 introuvable");
        return;
    }

    if (s_wifi_scan_sent) {
        ESP_LOGW(TAG, "Scan Wi-Fi déjà envoyé, on ne renvoie pas");
        return;
    }
    if (!s_pairing_finish_done) {
        ESP_LOGW(TAG, "Scan Wi-Fi en attente : PairingFinish pas encore validé");
        gopro_send_pairing_finish();
        return;
    }

    gopro_send_network_start_scan();
}
static esp_err_t gopro_send_shutter_off(void)
{
    uint8_t cmd[] = {0x03, 0x01, 0x01, 0x00}; // SetShutter OFF

    if (!s_ble_connected || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Shutter OFF impossible : BLE non connecté");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_cmd_handle == 0) {
        ESP_LOGW(TAG, "Shutter OFF impossible : GP-0072 handle absent");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_shutter_on_pending) {
        ESP_LOGW(TAG, "Shutter OFF ignoré : Shutter ON est encore en cours");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "RECOVERY : Envoi Set Shutter OFF pour sortir de connection lost");
    dump_hex("TX GP-0072 SetShutter OFF", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGW(TAG, "Erreur écriture Shutter OFF rc=%d", rc);
        return ESP_FAIL;
    }
    s_shutter_off_pending = true;
    s_shutter_on_pending = false;
    s_shutter_on_sent = false;

    return ESP_OK;
}

/*
 * Demande à la GoPro de scanner les réseaux Wi-Fi disponibles.
 *
 * Caractéristique utilisée :
 *   GP-0091 = Network Command
 *
 * Réponse attendue :
 *   GP-0092 = Network Response
 *
 * Format :
 *   02 = longueur
 *   02 = Feature ID Access Point
 *   02 = Action ID RequestStartScan
 */
static void gopro_send_network_start_scan(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible RequestStartScan : pas connecté");
        return;
    }

    if (s_net_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible RequestStartScan : GP-0091 introuvable");
        return;
    }

    if (!s_net_notify_enabled) {
        ESP_LOGW(TAG, "Impossible RequestStartScan : GP-0092 notify pas actif");
        return;
    }

    /*
     * OpenGoPro Network Management / Access Point:
     * 0x02 = longueur du payload utile
     * 0x02 = Feature ID Access Point
     * 0x02 = Action ID RequestStartScan
     */
    uint8_t cmd[] = {0x02, 0x02, 0x02};

    ESP_LOGW(TAG, "Envoi RequestStartScan Wi-Fi sur GP-0091...");
    dump_hex("TX GP-0091 RequestStartScan", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_net_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur ble_gattc_write_flat RequestStartScan rc=%d", rc);
    } else {
        s_wifi_scan_sent = true;
        ESP_LOGW(TAG, "RequestStartScan envoyé, attente réponse sur GP-0092");
    }
}
static void gopro_send_third_party_client_info(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible ThirdPartyClientInfo : pas connecté BLE");
        return;
    }

    if (s_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible ThirdPartyClientInfo : GP-0072 introuvable");
        return;
    }

    if (!s_notify_enabled) {
        ESP_LOGW(TAG, "Impossible ThirdPartyClientInfo : notifications GP-0073 pas actives");
        return;
    }

    if (s_third_party_info_sent) {
        ESP_LOGW(TAG, "ThirdPartyClientInfo déjà envoyé");
        return;
    }

    uint8_t cmd[] = {0x01, GOPRO_THIRD_PARTY_CLIENT_INFO_ACTION};

    ESP_LOGW(TAG, "Envoi SetThirdPartyClientInfo sur GP-0072...");
    dump_hex("TX GP-0072 ThirdPartyClientInfo", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur ThirdPartyClientInfo rc=%d", rc);
    } else {
        s_third_party_info_sent = true;
    }
}

static esp_err_t gopro_send_get_diag_statuses(void)
{
    /*
     * Get Status Values :
     * ID = 0x13
     *
     * On demande :
     * 11  = LCD Lock
     * 63  = contexte / menu UI
     * 82  = Ready
     * 114 = Camera Control ID
     */
    const uint8_t payload[] = {
        0x13,
        0x0B,   // 11 LCD Lock
        0x3F,   // 63 UI/contextual status
        0x52,   // 82 Ready
        0x59,   // 89 Flatmode
        0x5D,   // 93 Video Preset
        0x60,   // 96 Preset Group
        0x61,   // 97 Preset
        0x72    // 114 Camera Control ID
    };

    ESP_LOGW(TAG, "Diagnostic : demande statuts LCD Lock / UI / Ready / Control");
    dump_hex("TX GP-0076 GetStatusValues diag", payload, sizeof(payload));

    return gopro_write_packetized(
        s_query_handle,
        payload,
        sizeof(payload),
        "GetStatusValuesDiag"
    );
}
//demander à la GoPro la liste des réseaux trouvés
static void gopro_send_get_ap_entries(uint8_t scan_id, uint8_t start_index, uint8_t max_entries)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible RequestGetApEntries : pas connecté");
        return;
    }

    if (s_net_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible RequestGetApEntries : GP-0091 introuvable");
        return;
    }

    if (!s_net_notify_enabled) {
        ESP_LOGW(TAG, "Impossible RequestGetApEntries : GP-0092 notify pas actif");
        return;
    }

    /*
     * RequestGetApEntries:
     * Feature ID = 0x02
     * Action ID  = 0x03
     *
     * Protobuf:
     * 0x08 start_index
     * 0x10 max_entries
     * 0x18 scan_id
     */
    uint8_t cmd[] = {
        0x08,       // longueur des octets après celui-ci
        0x02,       // Feature ID Access Point
        0x03,       // Action ID Get AP Entries
        0x08, start_index,
        0x10, max_entries,
        0x18, scan_id
    };

    ESP_LOGW(TAG,
             "Envoi RequestGetApEntries scan_id=%u start=%u max=%u sur GP-0091...",
             scan_id, start_index, max_entries);

    dump_hex("TX GP-0091 RequestGetApEntries", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_net_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur ble_gattc_write_flat RequestGetApEntries rc=%d", rc);
    } else {
        s_get_ap_entries_sent = true;
        ESP_LOGW(TAG, "RequestGetApEntries envoyé, attente ResponseGetApEntries sur GP-0092");
    }
}

static void gopro_send_connect_new_ap(void)//Connecter la GoPro au Wi-Fi ESP32
{
    if (s_connect_new_sent) {
        ESP_LOGW(TAG, "ConnectNew déjà envoyé, on ne renvoie pas");
        return;
    }

    if (!s_net_notify_enabled) {
        ESP_LOGW(TAG, "Impossible ConnectNew : notifications GP-0092 pas actives");
        return;
    }

    if (s_net_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible ConnectNew : GP-0091 introuvable");
        return;
    }

    /*
     * RequestConnectNew vers GoPro-AP_test / GoPro123
     *
     * Payload OpenGoPro sans l'octet de longueur :
     *
     * 02 = Feature ID Access Point
     * 05 = Action ID ConnectNew
     *
     * 0A 0D "GoPro-AP_test" = ssid
     * 12 08 "GoPro123"      = password
     * 50 01                 = bypass_eula_check = true
     */
    const uint8_t payload[] = {
        0x02, 0x05,

        0x0A, 0x0D,
        'G', 'o', 'P', 'r', 'o', '-', 'A', 'P', '_', 't', 'e', 's', 't',

        0x12, 0x08,
        'G', 'o', 'P', 'r', 'o', '1', '2', '3',

        0x50, 0x01
    };
    s_diag_connectnew_ms = now_ms();

    ESP_LOGW(TAG,
            "[DIAG_LIVE] T_CONNECT_NEW=%lld ms : envoi RequestConnectNew vers GoPro-AP_test",
            (long long)s_diag_connectnew_ms);
    ESP_LOGW(TAG, "Envoi RequestConnectNew vers SSID GoPro-AP_test...");
    dump_hex("TX GP-0091 ConnectNew payload", payload, sizeof(payload));

    esp_err_t err = gopro_write_packetized(
        s_net_cmd_handle,
        payload,
        sizeof(payload),
        "RequestConnectNew"
    );

    if (err == ESP_OK) {
        s_connect_new_sent = true;
        ESP_LOGW(TAG, "RequestConnectNew envoyé, attente réponse/provisioning sur GP-0092");
    } else {
        ESP_LOGE(TAG, "Échec envoi RequestConnectNew");
    }
}

static void gopro_send_pairing_finish(void)
{
    if (s_pairing_finish_sent || s_pairing_finish_done) {
        ESP_LOGW(TAG, "PairingFinish déjà envoyé ou déjà validé");
        return;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible PairingFinish : pas connecté BLE");
        return;
    }

    if (s_net_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible PairingFinish : GP-0091 introuvable");
        return;
    }

    if (!s_net_notify_enabled) {
        ESP_LOGW(TAG, "Impossible PairingFinish : notifications GP-0092 pas actives");
        return;
    }

    /*
     * Set Pairing State / Pairing Finish
     *
     * UUID : GP-0091 Network Management Command
     * Feature ID = 0x03
     * Action ID  = 0x01
     *
     * Protobuf RequestPairingFinish :
     * field 1 result    = SUCCESS = 0  -> 08 00
     * field 2 phoneName = "ESP32"      -> 12 05 45 53 50 33 32
     */
    const uint8_t payload[] = {
        GOPRO_PAIRING_FEATURE_ID,
        GOPRO_PAIRING_FINISH_ACTION,

        0x08, 0x00,

        0x12, 0x05,
        'E', 'S', 'P', '3', '2'
    };

    ESP_LOGW(TAG, "Envoi PairingFinish sur GP-0091...");
    dump_hex("TX GP-0091 PairingFinish payload", payload, sizeof(payload));

    esp_err_t err = gopro_write_packetized(
        s_net_cmd_handle,
        payload,
        sizeof(payload),
        "PairingFinish"
    );

    if (err == ESP_OK) {
        s_pairing_finish_sent = true;
        ESP_LOGW(TAG, "PairingFinish envoyé, attente réponse GP-0092");
    } else {
        ESP_LOGE(TAG, "Échec envoi PairingFinish");
    }
}


void gopro_ble_mark_wifi_lost(void)
{
    ESP_LOGW(TAG, "GoPro Wi-Fi perdu côté AP -> reset état Wi-Fi interne BLE");

    s_wifi_connection_done = false;
    s_wifi_scan_sent = false;
    s_get_ap_entries_sent = false;
    s_connect_new_sent = false;

    s_pairing_finish_sent = false;
    s_pairing_finish_done = false;
    s_third_party_info_sent = false;
    s_third_party_info_done = false;

    s_last_scan_id = -1;
    s_last_total_entries = 0;

    s_net_rx_len = 0;
    s_net_rx_expected_len = 0;
    s_net_rx_in_progress = false;

    gopro_reset_livestream_state();
}

/*
 * Configure le mode livestream de la GoPro.
 *
 * Important :
 * cette fonction ne lance pas encore le live.
 * Elle configure seulement l’URL RTMP, la résolution, le bitrate et la lentille.
 *
 * Si la GoPro répond OK, il faut ensuite demander le LivestreamStatus
 * jusqu’à obtenir l’état READY.
 */

static esp_err_t gopro_send_set_livestream_mode(void)
{
    if (s_livestream_mode_sent) {
        ESP_LOGW(TAG, "SetLivestreamMode déjà envoyé");
        return ESP_OK;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE ||
        !s_gopro_ready ||
        s_cmd_handle == 0) {

        ESP_LOGW(TAG,
                 "Impossible SetLivestreamMode : GoPro non prête");
        return ESP_ERR_INVALID_STATE;
    }

    const char *url = GOPRO_RTMP_URL;
    size_t url_len = strlen(url);

    if (url_len == 0 || url_len > 100) {
        ESP_LOGE(TAG, "URL RTMP invalide");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t payload[128];
    size_t pos = 0;

    /*
     * Feature ID = F1
     * Action     = 79 SetLivestreamMode
     */
    payload[pos++] = 0xF1;
    payload[pos++] = 0x79;

    /* URL */
    payload[pos++] = 0x0A;
    payload[pos++] = (uint8_t)url_len;

    memcpy(&payload[pos], url, url_len);
    pos += url_len;

    /* Enregistrement SD pendant le live */
    payload[pos++] = 0x10;
    payload[pos++] = 0x01;

    /* Résolution livestream : 720p */
    payload[pos++] = 0x18;
    payload[pos++] = 0x07;

    /* Bitrate minimum : 2500 kb/s */
    payload[pos++] = 0x38;
    payload[pos++] = 0xC4;
    payload[pos++] = 0x13;

    /* Bitrate maximum : 6000 kb/s */
    payload[pos++] = 0x40;
    payload[pos++] = 0xF0;
    payload[pos++] = 0x2E;

    /* Bitrate de départ : 4000 kb/s */
    payload[pos++] = 0x48;
    payload[pos++] = 0xA0;
    payload[pos++] = 0x1F;

    /* Lens Wide */
    payload[pos++] = 0x50;
    payload[pos++] = 0x00;
    s_diag_setmode_ms = now_ms();

    ESP_LOGW(TAG,
             "[DIAG_LIVE] T_SET_MODE=%lld ms : envoi SetLivestreamMode",
             (long long)s_diag_setmode_ms);

    ESP_LOGW(TAG,
             "Envoi SetLivestreamMode vers %s",
             url);

    dump_hex(
        "TX GP-0072 SetLivestreamMode payload",
        payload,
        (int)pos
    );

    esp_err_t err = gopro_write_packetized(
        s_cmd_handle,
        payload,
        pos,
        "SetLivestreamMode"
    );

    if (err == ESP_OK) {
        s_livestream_mode_sent = true;

        ESP_LOGW(TAG,
                 "SetLivestreamMode envoyé, attente réponse sur GP-0073");
    } else {
        ESP_LOGE(TAG,
                 "Échec envoi SetLivestreamMode");
    }

    return err;
}
/*
 * Lance réellement le live.
 *
 * À ce stade, la GoPro doit déjà être :
 * - connectée au Wi-Fi
 * - configurée en mode livestream
 * - en état READY
 * - en contrôle externe
 *////02 = longueur//02 = feature Access Point //02 = RequestStartScan  la GoPro répondait :02 01 02 ...
//03 = longueur du message utile  01 = commande SetShutter ...
static esp_err_t gopro_send_shutter_on(void)
{
    if (s_shutter_on_sent) {
        ESP_LOGW(TAG, "Shutter ON déjà envoyé, on ne renvoie pas");
        return ESP_OK;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible Shutter ON : pas connecté BLE");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_gopro_ready) {
        ESP_LOGW(TAG, "Impossible Shutter ON : GoPro pas ready");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible Shutter ON : GP-0072 introuvable");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Set Shutter ON officiel OpenGoPro :
     * 0x03 = longueur des 3 octets suivants
     * 0x01 = Command ID Set Shutter
     * 0x01 = longueur du paramètre mode
     * 0x01 = mode ON
     *
     * Donc : 03 01 01 01
     */
    uint8_t cmd[] = {0x03, 0x01, 0x01, 0x01};

    s_diag_shutter_on_ms = now_ms();

    ESP_LOGW(TAG,
            "[DIAG_LIVE] T_SHUTTER_ON=%lld ms : envoi SetShutter ON",
            (long long)s_diag_shutter_on_ms);

    ESP_LOGW(TAG, "TEST CORRIGÉ : Envoi Set Shutter ON officiel sur GP-0072.");
    dump_hex("TX GP-0072 SetShutter ON", cmd, sizeof(cmd));

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_cmd_handle,
        cmd,
        sizeof(cmd),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur Set Shutter ON rc=%d", rc);
        return ESP_FAIL;
    }

    s_shutter_on_pending = true;
    s_shutter_off_pending = false;
    ESP_LOGW(TAG, "Set Shutter ON envoyé, attente réponse sur GP-0073");
    return ESP_OK;
}
static void gopro_delayed_start_after_ready_task(void *arg)
{
    ESP_LOGW(TAG, "READY confirmé -> attente 2500 ms avant démarrage réel");
    vTaskDelay(pdMS_TO_TICKS(2500));

    /*
     * On redonne explicitement le contrôle externe juste avant de lancer.
     * La doc indique que SetCameraControl sert à sortir des menus/contextes
     * et à reprendre le contrôle de la caméra.
     */
    ESP_LOGW(TAG, "READY stable -> SetCameraControl EXTERNAL avant Shutter");

    s_camera_control_sent = false;
    s_shutter_on_sent = false;
    s_shutter_on_pending = false;

    gopro_send_set_camera_control_external();

    vTaskDelete(NULL);
}

static void gopro_subscribe_query_response(void)//activer les notifications sur GP-0077
{
    if (!s_security_ok) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0077 : sécurité BLE pas encore OK");
        return;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0077 : pas connecté");
        return;
    }

    if (s_query_rsp_handle == 0) {
        ESP_LOGW(TAG, "Impossible subscribe GP-0077 : handle introuvable");
        return;
    }

    s_query_rsp_cccd_handle = s_query_rsp_handle + 1;

    uint8_t notify_on[] = {0x01, 0x00};

    ESP_LOGW(TAG, "Activation notifications GP-0077...");
    ESP_LOGW(TAG, "GP-0077 value handle=%d, CCCD estimé=%d",
             s_query_rsp_handle, s_query_rsp_cccd_handle);

    int rc = ble_gattc_write_flat(
        s_conn_handle,
        s_query_rsp_cccd_handle,
        notify_on,
        sizeof(notify_on),
        gopro_on_write_done,
        NULL
    );

    if (rc != 0) {
        ESP_LOGE(TAG, "Erreur activation notifications GP-0077 rc=%d", rc);
    } else {
        s_query_notify_enabled = true;
        ESP_LOGW(TAG, "Notifications GP-0077 activées");
    }
}
static void gopro_delayed_subscribe_query_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));

    ESP_LOGW(TAG, "Activation différée notifications GP-0077...");
    gopro_subscribe_query_response();

    vTaskDelete(NULL);
}
/*
 * Demande l’état actuel du livestream.
 *
 * On envoie cette commande sur GP-0076, pas sur GP-0072.
 *
 * États importants :
 * 0 = IDLE
 * 1 = CONFIG
 * 2 = READY
 * 3 = STREAMING
 * 5 = FAILED
 * 7 = UNAVAILABLE
 *
 * On ne doit envoyer Shutter ON que lorsque l’état vaut READY.
 */
static esp_err_t gopro_send_get_livestream_status(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible GetLivestreamStatus : pas connecté BLE");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_query_handle == 0) {
        ESP_LOGW(TAG, "Impossible GetLivestreamStatus : GP-0076 introuvable");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_query_notify_enabled) {
        ESP_LOGW(TAG, "Impossible GetLivestreamStatus : notifications GP-0077 pas actives");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Get Livestream Status :
     * Feature ID = 0xF5
     * Action ID  = 0x74
     *
     * Payload protobuf sans champ supplémentaire :
     * F5 74
     */
    const uint8_t payload[] = {
        GOPRO_LIVE_STATUS_FEATURE_ID,
        GOPRO_LIVE_GET_STATUS_ACTION
    };

    ESP_LOGW(TAG, "Envoi GetLivestreamStatus sur GP-0076...");
    dump_hex("TX GP-0076 GetLivestreamStatus payload", payload, sizeof(payload));

    return gopro_write_packetized(
        s_query_handle,
        payload,
        sizeof(payload),
        "GetLivestreamStatus"
    );
}

 static void gopro_livestream_status_poll_task(void *arg)
{
    ESP_LOGW(TAG, "Polling LivestreamStatus démarré");

    int state6_count = 0;

    for (int i = 0; i < 20; i++) {
        ESP_LOGW(TAG, "Polling LivestreamStatus tentative %d/20", i + 1);

        gopro_send_get_livestream_status();

        /*
         * On laisse le handler de réponse mettre à jour s_livestream_state.
         */
        vTaskDelay(pdMS_TO_TICKS(700));

        /*
         * Cas le plus important :
         * La GoPro confirme STREAMING. On arrête tout.
         */
        if (s_livestream_state == 3) {
            ESP_LOGW(TAG, "Polling : STREAMING confirmé, arrêt du polling");

            s_shutter_on_sent = true;
            s_shutter_on_pending = false;

            gopro_mark_livestream_started();

            vTaskDelete(NULL);
            return;
        }

        /*
         * READY : le handler a normalement lancé la tâche différée
         * SetCameraControl + Shutter ON. Donc on arrête le polling.
         */
        if (s_livestream_state == 2 ||
            s_livestream_ready ||
            s_shutter_on_pending ||
            s_shutter_on_sent) {

            ESP_LOGW(TAG, "Polling : READY ou démarrage en cours, arrêt du polling");

            vTaskDelete(NULL);
            return;
        }

        /*
         * FAILED / UNAVAILABLE : on ne continue pas à spammer.
         */
        if (s_livestream_state == 5 || s_livestream_state == 7) {
            ESP_LOGW(TAG,
                     "Polling : livestream FAILED/UNAVAILABLE, arrêt du polling");

            s_livestream_mode_sent = false;
            s_camera_control_sent = false;
            s_shutter_on_sent = false;
            s_shutter_on_pending = false;

            vTaskDelete(NULL);
            return;
        }

        /*
         * State 6 : état intermédiaire. On observe, mais on ne force pas
         * Shutter OFF immédiatement.
         */
        if (s_livestream_state == 6) {
            state6_count++;

            ESP_LOGW(TAG,
                     "Polling : state=6 observé (%d fois), on attend encore",
                     state6_count);
        }
    }

    ESP_LOGW(TAG, "Polling LivestreamStatus terminé sans READY/STREAMING");

    s_livestream_mode_sent = false;
    s_camera_control_sent = false;
    s_shutter_on_sent = false;
    s_shutter_on_pending = false;
    s_shutter_on_pending = false;

    gopro_mark_livestream_failed();

    vTaskDelete(NULL);
}


static void gopro_check_status_after_shutter_task(void *arg)
{
    ESP_LOGW(TAG, "Diagnostic post-Shutter : attente 5s puis lecture LivestreamStatus");

    vTaskDelay(pdMS_TO_TICKS(5000));

    ESP_LOGW(TAG, "Diagnostic post-Shutter : GetLivestreamStatus après SetShutter accepté");
    gopro_send_get_livestream_status();

    vTaskDelete(NULL);
}
/*
 * Demande à la GoPro de laisser le contrôle à un périphérique externe.
 *
 * Cette étape est utile avant Shutter ON, car la GoPro peut être sur l’écran READY
 * mais refuser le déclenchement automatique si le contrôle externe n’est pas actif.
 */
static esp_err_t gopro_send_set_camera_control_external(void)
{
    if (s_camera_control_sent) {
        ESP_LOGW(TAG, "SetCameraControl déjà envoyé");
        return ESP_OK;
    }

    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible SetCameraControl : pas connecté BLE");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_cmd_handle == 0) {
        ESP_LOGW(TAG, "Impossible SetCameraControl : GP-0072 introuvable");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Set Camera Control :
     * Feature ID = 0xF1
     * Action ID  = 0x69
     *
     * RequestSetCameraControlStatus :
     * field 1 = camera_control_status
     * CAMERA_EXTERNAL_CONTROL = 2
     *
     * Protobuf : 08 02
     */
    const uint8_t payload[] = {
        GOPRO_LIVE_CMD_FEATURE_ID,
        GOPRO_CAMERA_CONTROL_ACTION,
        0x08, GOPRO_CAMERA_CONTROL_EXTERNAL
    };

    ESP_LOGW(TAG, "Envoi SetCameraControl EXTERNAL sur GP-0072...");
    dump_hex("TX GP-0072 SetCameraControl payload", payload, sizeof(payload));

    esp_err_t err = gopro_write_packetized(
        s_cmd_handle,
        payload,
        sizeof(payload),
        "SetCameraControlExternal"
    );

    if (err == ESP_OK) {
        s_camera_control_sent = true;
    }

    return err;
}


static bool buffer_contains_text(const uint8_t *buf, int len, const char *text)
{
    int text_len = strlen(text);

    if (buf == NULL || text == NULL || len <= 0 || text_len <= 0) {
        return false;
    }

    for (int i = 0; i <= len - text_len; i++) {
        if (memcmp(&buf[i], text, text_len) == 0) {
            return true;
        }
    }

    return false;
}
//Reconstruction des messages longs coté réception
static void gopro_handle_full_network_message(const uint8_t *data, size_t len)
{
    ESP_LOGW(TAG, "Message GP-0092 complet reconstruit len=%u", (unsigned)len);
    dump_hex("RX GP-0092 FULL", data, len);

    if (s_wifi_connection_done) {
    ESP_LOGW(TAG,
             "Résultat scan Wi-Fi ignoré : GoPro déjà connectée à l'AP");
    return;
}

if (s_livestream_mode_sent) {
    ESP_LOGW(TAG,
             "Livestream déjà configuré : on ignore les anciens résultats de scan Wi-Fi");
    return;
}

if (buffer_contains_text(data, (int)len, "GoPro-AP_test")) {
    ESP_LOGW(TAG, "SSID GoPro-AP_test trouvé dans message complet");

    if (!s_connect_new_sent) {
        gopro_send_connect_new_ap();
    } else {
        ESP_LOGW(TAG, "ConnectNew déjà fait, on ne reconnecte pas la GoPro");
    }
}
}

static void gopro_handle_full_query_message(const uint8_t *data, size_t len)
{
    ESP_LOGW(TAG, "Message GP-0077 complet reconstruit len=%u", (unsigned)len);
    dump_hex("RX GP-0077 FULL", data, len);

    /*
     * Message attendu après reconstruction :
     * F5 F4 ...protobuf...
     *
     * F5 = Feature ID Query / LiveStreamStatus
     * F4 = Response GetLiveStreamStatus
     */
    if (len < 4) {
        ESP_LOGW(TAG, "GP-0077 FULL trop court");
        return;
    }

    if (data[0] != GOPRO_LIVE_STATUS_FEATURE_ID ||
        (data[1] != GOPRO_LIVE_GET_STATUS_RSP &&
         data[1] != GOPRO_LIVE_STATUS_NOTIF)) {
        ESP_LOGW(TAG, "GP-0077 FULL pas un LivestreamStatus");
        return;
    }

    /*
     * NotifyLiveStreamStatus :
     * field 1 = live_stream_status
     *
     * En protobuf simple :
     * 0x08 XX = field 1, valeur XX
     */
    int live_state = -1;
    int live_error = -1;

    for (int i = 2; i < (int)len - 1; i++) {
        if (data[i] == 0x08) {
            live_state = data[i + 1];
        }

        if (data[i] == 0x10) {
            live_error = data[i + 1];
        }
    }

    ESP_LOGW(TAG, "LivestreamStatus complet : state=%d error=%d",live_state, live_error);
    s_livestream_state = live_state;

    /*
     * États importants :
     * 0 = IDLE
     * 1 = CONFIG
     * 2 = READY
     * 3 = STREAMING
     * 5 = FAILED
     * 7 = UNAVAILABLE
     */
    if (live_state == 2) {
        if (!s_livestream_ready) {
            ESP_LOGW(TAG, "Livestream READY -> démarrage différé avec SetCameraControl");
            s_livestream_ready = true;

            xTaskCreate(
                gopro_delayed_start_after_ready_task,
                "gopro_ready_start",
                4096,
                NULL,
                5,
                NULL
            );
        } else {
            ESP_LOGW(TAG, "Livestream READY déjà traité, on ne relance pas la tâche");
        }

        return;
    }else if (live_state == 3) {
        s_diag_last_streaming_ms = now_ms();

        ESP_LOGW(TAG,
                "[DIAG_LIVE] T_STREAMING=%lld ms : state=3 STREAMING, delta_shutter=%lld ms, delta_setmode=%lld ms",
                (long long)s_diag_last_streaming_ms,
                (long long)(s_diag_last_streaming_ms - s_diag_shutter_on_ms),
                (long long)(s_diag_last_streaming_ms - s_diag_setmode_ms));
        ESP_LOGW(TAG, "Livestream STREAMING détecté");

        s_shutter_on_sent = true;
        s_shutter_on_pending = false;

        gopro_mark_livestream_started();

        return;

    } else if (live_state == 5 || live_state == 7) {
        ESP_LOGW(TAG, "Livestream erreur ou indisponible state=%d error=%d",
                live_state, live_error);

        s_livestream_mode_sent = false;
        s_livestream_status_sent = false;
        s_livestream_ready = false;
        s_camera_control_sent = false;
        s_shutter_on_sent = false;
        s_shutter_on_pending = false;

        gopro_mark_livestream_failed();

        return;
    }else {
        ESP_LOGW(TAG, "Livestream pas encore READY : state=%d error=%d",
                 live_state, live_error);
    }
}

static void gopro_request_security(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "Impossible sécurité BLE : pas connecté");
        return;
    }

    gopro_log_security_state("avant security_initiate");

    if (s_security_requested) {
        ESP_LOGW(TAG, "Sécurité BLE déjà demandée");
        return;
    }

    s_security_requested = true;

    ESP_LOGW(TAG, "Demande sécurité BLE avec ble_gap_security_initiate...");

    int rc = ble_gap_security_initiate(s_conn_handle);

    ESP_LOGW(TAG, "ble_gap_security_initiate rc=%d", rc);
    gopro_log_security_state("après security_initiate");

    /*
     * Chez toi, rc=8. On teste donc l'appel direct pairing.
     * Ce n'est pas la méthode finale idéale, mais c'est utile pour diagnostic.
     */
    if (rc != 0) {
        ESP_LOGW(TAG, "security_initiate a échoué, tentative directe ble_gap_pair_initiate...");

        int rc2 = ble_gap_pair_initiate(s_conn_handle);

        ESP_LOGW(TAG, "ble_gap_pair_initiate rc=%d", rc2);
        gopro_log_security_state("après pair_initiate");
    }
}

static void gopro_log_security_state(const char *where)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "[SEC] %s : pas de connexion", where);
        return;
    }

    struct ble_gap_conn_desc desc;
    int rc = ble_gap_conn_find(s_conn_handle, &desc);

    if (rc != 0) {
        ESP_LOGW(TAG, "[SEC] %s : ble_gap_conn_find rc=%d", where, rc);
        return;
    }

    ESP_LOGW(TAG,
             "[SEC] %s : encrypted=%d authenticated=%d bonded=%d key_size=%d",
             where,
             desc.sec_state.encrypted,
             desc.sec_state.authenticated,
             desc.sec_state.bonded,
             desc.sec_state.key_size);
}

static int gopro_gap_event(struct ble_gap_event *event, void *arg)
{
    struct ble_hs_adv_fields fields;

    switch (event->type) {

    case BLE_GAP_EVENT_DISC:
        memset(&fields, 0, sizeof(fields));

        if (ble_hs_adv_parse_fields(&fields,
                                    event->disc.data,
                                    event->disc.length_data) != 0) {
            return 0;
        }

        bool service_ok = adv_has_gopro_service(&fields);
        bool name_ok = adv_name_contains_gopro(&fields);

        if (service_ok || name_ok) {
            s_gopro_found = true;

            ESP_LOGW(TAG, "=======================================");
            ESP_LOGW(TAG, "GoPro détectée en BLE !");
            ESP_LOGW(TAG, "Adresse BLE : %02X:%02X:%02X:%02X:%02X:%02X",
                     event->disc.addr.val[5],
                     event->disc.addr.val[4],
                     event->disc.addr.val[3],
                     event->disc.addr.val[2],
                     event->disc.addr.val[1],
                     event->disc.addr.val[0]);
            ESP_LOGW(TAG, "RSSI : %d dBm", event->disc.rssi);
            ESP_LOGW(TAG, "Service FEA6 : %s", service_ok ? "OUI" : "NON");
            ESP_LOGW(TAG, "Nom GoPro : %s", name_ok ? "OUI" : "NON");
            print_adv_name(&fields);
            ESP_LOGW(TAG, "=======================================");

            if (!s_ble_connected && !s_connecting) {
                int64_t now = now_ms();

                ESP_LOGW(TAG, "Type annonce BLE event_type=%d", event->disc.event_type);

                if (!adv_is_connectable(event->disc.event_type)) {
                    ESP_LOGW(TAG, "Annonce GoPro non connectable, on attend une annonce connectable");
                    return 0;
                }

                if ((now - s_last_connect_attempt_ms) < 5000) {
                    ESP_LOGW(TAG, "Connexion BLE déjà tentée récemment, attente...");
                    return 0;
                }

                if (s_connect_fail_count >= 5) {
                    ESP_LOGW(TAG, "Plusieurs échecs BLE, on continue quand même à scanner...");
                    s_connect_fail_count = 0;
                }

                int rc;

                s_connecting = true;
                s_last_connect_attempt_ms = now;
                memcpy(&s_gopro_addr, &event->disc.addr, sizeof(ble_addr_t));

                ESP_LOGW(TAG, "Arrêt du scan BLE avant connexion...");
                rc = ble_gap_disc_cancel();

                if (rc != 0 && rc != BLE_HS_EALREADY) {
                    ESP_LOGW(TAG, "ble_gap_disc_cancel rc=%d", rc);
                }

                ESP_LOGW(TAG, "Tentative de connexion BLE à la GoPro...");
                //Quand la GoPro est détectée, le code arrête le scan et lance
                rc = ble_gap_connect(
                    s_own_addr_type,
                    &s_gopro_addr,
                    30000,
                    NULL,
                    gopro_gap_event,
                    NULL
                );

                if (rc != 0) {
                    ESP_LOGE(TAG, "Erreur ble_gap_connect rc=%d", rc);
                    s_connecting = false;
                    s_connect_fail_count++;
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    gopro_ble_start_scan();
                }
            }
        }

        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX: {
    int len = OS_MBUF_PKTLEN(event->notify_rx.om);

    uint8_t buf[256];
    if (len > (int)sizeof(buf)) {
        len = sizeof(buf);
    }

    int rc = os_mbuf_copydata(event->notify_rx.om, 0, len, buf);
    if (rc != 0) {
        ESP_LOGW(TAG, "Erreur os_mbuf_copydata rc=%d", rc);
        return 0;
    }

    if (event->notify_rx.attr_handle == s_rsp_handle) {
    ESP_LOGW(TAG, "Notification GP-0073 reçue attr_handle=%d",
             event->notify_rx.attr_handle);

    dump_hex("RX GP-0073", buf, len);

    /*
     * GP-0073 = réponses aux commandes envoyées sur GP-0072.
     *
     * Ici on reçoit :
     * - SetLivestreamMode
     * - SetCameraControl
     * - SetShutter
     * - GetHardwareInfo
     */

    /*
     * 1) Réponse à SetLivestreamMode.
     * Exemple attendu : 04 F1 F9 08 01
     */
    if (len >= 5 &&
        buf[1] == GOPRO_LIVE_CMD_FEATURE_ID &&
        buf[2] == GOPRO_LIVE_SET_MODE_RSP) {

        int result = -1;

        if (buf[3] == 0x08) {
            result = buf[4];
        }

        ESP_LOGW(TAG, "Réponse SetLivestreamMode détectée : result=%d", result);

        if (result == 1) {
            ESP_LOGW(TAG, "SetLivestreamMode OK -> polling GetLivestreamStatus");

            s_livestream_ready = false;
            s_livestream_status_poll_count = 0;

            xTaskCreate(
                gopro_livestream_status_poll_task,
                "gopro_live_poll",
                4096,
                NULL,
                5,
                NULL
            );
        } else {
            ESP_LOGW(TAG, "SetLivestreamMode refusé, on ne démarre pas le live");
        }

        return 0;
    }
    if (len >= 3 && buf[1] == GOPRO_THIRD_PARTY_CLIENT_INFO_ACTION) {
        int status = buf[2];

        ESP_LOGW(TAG, "Réponse ThirdPartyClientInfo détectée : status=%d", status);

        if (status == 0) {
            ESP_LOGW(TAG, "ThirdPartyClientInfo OK -> lancement scan Wi-Fi");
            s_third_party_info_done = true;
            gopro_send_network_start_scan();
        } else {
            ESP_LOGW(TAG, "ThirdPartyClientInfo refusé status=%d -> on tente quand même scan Wi-Fi");
            s_third_party_info_done = false;
            gopro_send_network_start_scan();
        }

        return 0;
    }

    /*
     * 2) Réponse à SetCameraControl.
     * Exemple attendu : 04 F1 E9 08 01
     */
    if (len >= 5 &&
        buf[1] == GOPRO_LIVE_CMD_FEATURE_ID &&
        buf[2] == GOPRO_CAMERA_CONTROL_RSP) {

        int result = -1;

        if (buf[3] == 0x08) {
            result = buf[4];
        }

        ESP_LOGW(TAG, "Réponse SetCameraControl détectée : result=%d", result);

        if (result == 1) {
            ESP_LOGW(TAG, "SetCameraControl OK -> Shutter ON");
            gopro_send_shutter_on();
        } else {
            ESP_LOGW(TAG, "SetCameraControl refusé, on ne lance pas Shutter");
        }

        return 0;
    }

    /*
     * 3) Réponse à SetShutter.
     * Exemple possible : 02 01 00 ou 02 01 02
     */
    if (len >= 3 && buf[1] == GOPRO_SHUTTER_ACTION) {
    int status = buf[2];

    ESP_LOGW(TAG, "Réponse SetShutter détectée : status=%d", status);

    if (status == 0) {

    /*
     * Même réponse BLE pour Shutter ON et Shutter OFF : 02 01 00.
     * Donc on doit regarder quelle commande était en attente.
     */
    if (s_shutter_off_pending && !s_shutter_on_pending) {
        ESP_LOGW(TAG, "SetShutter OFF accepté : nettoyage terminé");

        s_shutter_off_pending = false;
        s_shutter_on_pending = false;
        s_shutter_on_sent = false;

        return 0;
    }

    ESP_LOGW(TAG, "SetShutter ON accepté");
    s_shutter_on_sent = true;
    s_shutter_on_pending = false;
    s_shutter_off_pending = false;

    xTaskCreate(
        gopro_check_status_after_shutter_task,
        "gopro_post_shutter",
        4096,
        NULL,
        5,
        NULL
    );

    /*
     * IMPORTANT :
     * On ne marque PAS encore le live comme lancé ici.
     * Le vrai succès sera confirmé uniquement par LivestreamStatus state=3.
     */
    } else {
        ESP_LOGW(TAG, "SetShutter refusé status=%d", status);
        s_shutter_on_sent = false;
        s_shutter_on_pending = false;

        /*
         * Dans notre cas réel :
         * - la GoPro est READY
         * - CameraControl est OK
         * - mais SetShutter renvoie status=2
         *
         * Comme l'appui physique sur le bouton du haut fonctionne,
         * on teste la commande officielle PressButton.
         */
        if (status == 2) {
            ESP_LOGW(TAG, "SetShutter refusé status=2 : on ne tente plus HTTP pour l'instant");
            ESP_LOGW(TAG, "Prochaine étape : vérifier si le délai READY + CameraControl règle le problème");
        }
    }

    return 0;
}
    /*
     * 4) Réponse à GetHardwareInfo.
     */
    if (len >= 4 && buf[2] == 0x3C && buf[3] == 0x00) {
        s_gopro_ready = true;
        ESP_LOGW(TAG, "GoPro BLE READY : Get Hardware Info OK");

        gopro_try_start_wifi_scan();
        return 0;
    }

    return 0;

} else if (event->notify_rx.attr_handle == s_query_rsp_handle) {
    ESP_LOGW(TAG, "Notification GP-0077 QUERY RESPONSE reçue attr_handle=%d",
             event->notify_rx.attr_handle);

    dump_hex("RX GP-0077", buf, len);

    /*
     * GP-0077 peut arriver en message court ou en message long packetisé.
     *
     * Message long :
     * 20 22 ... = premier paquet, longueur totale 0x22
     * 80 ...    = continuation
     */

    if (len >= 2 && (buf[0] & 0xE0) == 0x20) {
        s_query_rx_expected_len = ((buf[0] & 0x1F) << 8) | buf[1];
        s_query_rx_len = 0;
        s_query_rx_in_progress = true;

        int first_payload_len = len - 2;

        if (first_payload_len > 0) {
            if ((size_t)first_payload_len > sizeof(s_query_rx_buf)) {
                first_payload_len = sizeof(s_query_rx_buf);
            }

            memcpy(s_query_rx_buf, &buf[2], first_payload_len);
            s_query_rx_len = first_payload_len;
        }

        ESP_LOGW(TAG,
                 "Début message GP-0077 long : expected=%u reçu=%u",
                 (unsigned)s_query_rx_expected_len,
                 (unsigned)s_query_rx_len);

        if (s_query_rx_len >= s_query_rx_expected_len) {
            s_query_rx_in_progress = false;
            gopro_handle_full_query_message(
                s_query_rx_buf,
                s_query_rx_expected_len
            );
        }

        return 0;
    }

    if (len >= 1 && (buf[0] & 0x80) == 0x80 && s_query_rx_in_progress) {
        int cont_payload_len = len - 1;

        if (cont_payload_len > 0) {
            size_t remaining = sizeof(s_query_rx_buf) - s_query_rx_len;

            if ((size_t)cont_payload_len > remaining) {
                cont_payload_len = remaining;
            }

            memcpy(&s_query_rx_buf[s_query_rx_len], &buf[1], cont_payload_len);
            s_query_rx_len += cont_payload_len;
        }

        ESP_LOGW(TAG,
                 "Continuation GP-0077 : reçu=%u / expected=%u",
                 (unsigned)s_query_rx_len,
                 (unsigned)s_query_rx_expected_len);

        if (s_query_rx_len >= s_query_rx_expected_len) {
            s_query_rx_in_progress = false;
            gopro_handle_full_query_message(
                s_query_rx_buf,
                s_query_rx_expected_len
            );
        }

        return 0;
    }

    /*
     * Cas rare : message GP-0077 court non packetisé.
     * Format direct : longueur + payload.
     */
    if (len >= 3 && buf[0] < 0x20) {
        uint8_t payload_len = buf[0];

        if (payload_len > len - 1) {
            payload_len = len - 1;
        }

        gopro_handle_full_query_message(&buf[1], payload_len);
        return 0;
    }

    return 0;

    } else if (event->notify_rx.attr_handle == s_net_rsp_handle) {
        ESP_LOGW(TAG, "Notification GP-0092 NETWORK reçue attr_handle=%d",
                event->notify_rx.attr_handle);

        dump_hex("RX GP-0092", buf, len);

        /*
 * Réponse à PairingFinish.
 *
 * Attendu :
 * 04 03 81 08 01
 *
 * 03 = Feature Pairing
 * 81 = réponse à PairingFinish
 * 08 01 = result OK
 */
if (len >= 5 &&
    buf[1] == GOPRO_PAIRING_FEATURE_ID &&
    buf[2] == GOPRO_PAIRING_FINISH_RSP) {

    int result = -1;

    if (buf[3] == 0x08) {
        result = buf[4];
    }

    ESP_LOGW(TAG, "Réponse PairingFinish détectée : result=%d", result);

    if (result == 1) {
        ESP_LOGW(TAG, "PairingFinish OK -> envoi ThirdPartyClientInfo");
        s_pairing_finish_done = true;
        gopro_send_third_party_client_info();
    } else {
        ESP_LOGW(TAG, "PairingFinish refusé result=%d", result);
    }

    return 0;
}

        /*
        * Notification indiquant un échec / refus de connexion Wi-Fi.
        * Cas observé dans tes logs :
        * RX GP-0092 len=5 data=04 02 0C 08 07
        *
        * 08 05 = connexion confirmée
        * 08 07 = connexion Wi-Fi non validée / échec côté GoPro
        */
        if (len == 5 &&
            buf[0] == 0x04 &&
            buf[1] == 0x02 &&
            buf[2] == 0x0C &&
            buf[3] == 0x08 &&
            buf[4] == 0x07) {

            ESP_LOGW(TAG, "Connexion Wi-Fi GoPro échouée côté GP-0092 : status=7");

            s_wifi_connection_done = false;
            s_wifi_scan_sent = false;
            s_get_ap_entries_sent = false;
            s_connect_new_sent = false;

            s_last_scan_id = -1;
            s_last_total_entries = 0;

            s_net_rx_len = 0;
            s_net_rx_expected_len = 0;
            s_net_rx_in_progress = false;

            gopro_reset_livestream_state();

            return 0;
        }
        /*
        * Notification / réponse confirmant la connexion Wi-Fi.
        * Cas observé dans les logs :
        * RX GP-0092 len=5 data=04 02 0C 08 05
        */
        if (len == 5 &&
            buf[0] == 0x04 &&
            buf[1] == 0x02 &&
            buf[2] == 0x0C &&
            buf[3] == 0x08 &&
            buf[4] == 0x05) {

            s_wifi_connection_done = true;
            ESP_LOGW(TAG, "Connexion Wi-Fi GoPro confirmée côté GP-0092");
        }

        /*
        * Reconstruction des réponses longues GP-0092.
        *
        * Exemple dans ton log :
        * 20 73 ...  = premier paquet long, longueur totale 0x73 = 115
        * 80 ...     = continuation 0
        * 81 ...     = continuation 1
            * etc.
        */
        if (len >= 2 && (buf[0] & 0xE0) == 0x20) {
            s_net_rx_expected_len = ((buf[0] & 0x1F) << 8) | buf[1];
            s_net_rx_len = 0;
            s_net_rx_in_progress = true;

            int first_payload_len = len - 2;
            if (first_payload_len > 0) {
                if ((size_t)first_payload_len > sizeof(s_net_rx_buf)) {
                    first_payload_len = sizeof(s_net_rx_buf);
                }

                memcpy(s_net_rx_buf, &buf[2], first_payload_len);
                s_net_rx_len = first_payload_len;
        }

        ESP_LOGW(TAG,
                "Début message GP-0092 long : expected=%u reçu=%u",
                (unsigned)s_net_rx_expected_len,
                (unsigned)s_net_rx_len);

        if (s_net_rx_len >= s_net_rx_expected_len) {
            s_net_rx_in_progress = false;
            gopro_handle_full_network_message(s_net_rx_buf, s_net_rx_expected_len);
        }

    } else if (len >= 1 && (buf[0] & 0x80) == 0x80 && s_net_rx_in_progress) {
        int cont_payload_len = len - 1;

        if (cont_payload_len > 0) {
            size_t remaining = sizeof(s_net_rx_buf) - s_net_rx_len;

            if ((size_t)cont_payload_len > remaining) {
                cont_payload_len = remaining;
            }

            memcpy(&s_net_rx_buf[s_net_rx_len], &buf[1], cont_payload_len);
            s_net_rx_len += cont_payload_len;
        }

        ESP_LOGW(TAG,
                "Continuation GP-0092 : reçu=%u / expected=%u",
                (unsigned)s_net_rx_len,
                (unsigned)s_net_rx_expected_len);

        if (s_net_rx_len >= s_net_rx_expected_len) {
            s_net_rx_in_progress = false;
            gopro_handle_full_network_message(s_net_rx_buf, s_net_rx_expected_len);
        }
    }

        if (buffer_contains_text(buf, len, "GoPro-AP_test")) {
        ESP_LOGW(TAG, "SSID GoPro-AP_test trouvé dans les résultats Wi-Fi");
        gopro_send_connect_new_ap();
    }

        /*
        * Cas observé dans ton log :
        * 0A 02 0B 08 05 10 01 18 0A 20 00
        *
        * 0x02 = Feature ID Access Point
        * 0x0B = NotifStartScanning
        * 0x08 0x05 = scanning_state = 5 = SCANNING_SUCCESS
            * 0x10 0x01 = scan_id = 1
        * 0x18 0x0A = total_entries = 10
        */
        if (len >= 9 && buf[1] == 0x02 && buf[2] == 0x0B) {
            ESP_LOGW(TAG, "Notification scan Wi-Fi détectée");

            int scanning_state = -1;
            int scan_id = -1;
            int total_entries = 0;

            for (int i = 3; i < len - 1; i += 2) {
                uint8_t field = buf[i];
                uint8_t value = buf[i + 1];

                if (field == 0x08) {
                    scanning_state = value;
                } else if (field == 0x10) {
                    scan_id = value;
                } else if (field == 0x18) {
                    total_entries = value;
                }
            }

            ESP_LOGW(TAG,
                    "Scan Wi-Fi state=%d scan_id=%d total_entries=%d",
                    scanning_state, scan_id, total_entries);

            /*
            * SCANNING_SUCCESS = 5.
            * Si le scan est réussi et qu'il y a des réseaux,
            * on demande les premières entrées.
            */
            if (scanning_state == 5 && scan_id >= 0 && total_entries > 0 && !s_get_ap_entries_sent) {
                s_last_scan_id = scan_id;
                s_last_total_entries = total_entries;

                uint8_t max_entries = total_entries;
                if (max_entries > 15) {
                max_entries = 15;
                }

                gopro_send_get_ap_entries((uint8_t)scan_id, 0, max_entries);
            }
        }
    }else {
            ESP_LOGW(TAG, "Notification BLE inconnue attr_handle=%d",
                    event->notify_rx.attr_handle);

            dump_hex("RX unknown", buf, len);
        }

        return 0;
    }

        case BLE_GAP_EVENT_DISC_COMPLETE:
            ESP_LOGI(TAG, "Scan BLE terminé, redémarrage du scan...");
            gopro_ble_start_scan();
            return 0;

        case BLE_GAP_EVENT_CONNECT:
        s_net_cmd_handle = 0;
        s_net_rsp_handle = 0;
        s_net_rsp_cccd_handle = 0;
        s_net_notify_enabled = false;
        s_disc_stage = DISC_CHR_NONE;
        s_connecting = false;
        s_get_ap_entries_sent = false;
        s_last_scan_id = -1;
        s_last_total_entries = 0;
        s_connect_new_sent = false;
        s_net_rx_len = 0;
        s_net_rx_expected_len = 0;
        s_net_rx_in_progress = false;
        s_livestream_mode_sent = false;
        s_livestream_status_sent = false;
        s_livestream_ready = false;
        s_livestream_status_poll_count = 0;
        s_wifi_connection_done = false;
        s_shutter_on_sent = false;
        s_query_handle = 0;
        s_query_rsp_handle = 0;
        s_query_rsp_cccd_handle = 0;
        s_query_notify_enabled = false;

        s_camera_control_sent = false;
        s_shutter_on_pending = false;
        s_query_rx_len = 0;
        s_query_rx_expected_len = 0;
        s_query_rx_in_progress = false;
        s_pairing_finish_sent = false;
        s_pairing_finish_done = false;
    

        if (event->connect.status == 0) {
            ESP_LOGW(TAG, "Connexion BLE réussie avec la GoPro !");
            s_ble_connected = true;
            s_connect_fail_count = 0;

            s_conn_handle = event->connect.conn_handle;

            s_gopro_svc_start = 0;
            s_gopro_svc_end   = 0;
            s_cmd_handle      = 0;
            s_rsp_handle      = 0;
            s_rsp_cccd_handle = 0;
            s_notify_enabled = false;
            s_hw_info_sent = false;
            s_security_requested = false;
            s_security_ok = false;
            s_wifi_scan_sent = false;
            s_gopro_ready = false;
            s_net_svc_start = 0;
            s_net_svc_end = 0;

            ESP_LOGW(TAG, "Connexion BLE OK. Demande sécurité/pairing...");
            gopro_request_security();
        } else {
            ESP_LOGW(TAG, "Connexion BLE échouée, status=%d", event->connect.status);
            s_ble_connected = false;
            s_connect_fail_count++;
            vTaskDelay(pdMS_TO_TICKS(30000));
            gopro_ble_start_scan();
        }
        return 0;

                case BLE_GAP_EVENT_DISCONNECT: {
                    const bool session_was_ready = s_gopro_ready;

                    ESP_LOGW(TAG,
                            "Déconnexion BLE, reason=%d, session_was_ready=%d",
                            event->disconnect.reason,
                            session_was_ready);

                    s_ble_connected = false;
                    s_connecting = false;
                    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;

                    s_cmd_handle = 0;
                    s_rsp_handle = 0;
                    s_rsp_cccd_handle = 0;
                    s_notify_enabled = false;
                    s_hw_info_sent = false;

                    s_security_requested = false;
                    s_security_ok = false;

                    s_connect_fail_count++;

                    s_get_ap_entries_sent = false;
                    s_last_scan_id = -1;
                    s_last_total_entries = 0;
                    s_connect_new_sent = false;

                    s_net_cmd_handle = 0;
                    s_net_rsp_handle = 0;
                    s_net_rsp_cccd_handle = 0;
                    s_net_notify_enabled = false;

                    s_net_rx_len = 0;
                    s_net_rx_expected_len = 0;
                    s_net_rx_in_progress = false;
                    s_wifi_connection_done = false;

                    s_query_handle = 0;
                    s_query_rsp_handle = 0;
                    s_query_rsp_cccd_handle = 0;
                    s_query_notify_enabled = false;

                    s_shutter_on_pending = false;
                    s_query_rx_len = 0;
                    s_query_rx_expected_len = 0;
                    s_query_rx_in_progress = false;

                    s_pairing_finish_sent = false;
                    s_pairing_finish_done = false;
                    s_third_party_info_sent = false;
                    s_third_party_info_done = false;

                    s_gopro_ready = false;

                    gopro_reset_livestream_state();

                    /*
                    * Ancien comportement conservé, mais seulement après
                    * une vraie session BLE complètement initialisée.
                    */
                    if (session_was_ready) {
                        ESP_LOGW(TAG,
                                "GoPro perdue après une session valide : "
                                "redémarrage complet de l'ESP32");

                        vTaskDelay(pdMS_TO_TICKS(300));
                        esp_restart();
                        return 0;
                    }

                    /*
                    * Échec pendant la connexion ou le pairing :
                    * surtout ne pas redémarrer l'ESP32 en boucle.
                    */
                    uint32_t retry_delay_ms = 15000;

                    if (s_last_security_fail_status == GOPRO_BLE_SM_PEER_REPEATED) {
                        if (s_security_repeated_count == 1) {
                            retry_delay_ms = 60000;
                        } else {
                            retry_delay_ms = 90000;
                        }

                        ESP_LOGW(TAG,
                                "Échec pairing répété : nouveau scan dans %lu ms",
                                (unsigned long)retry_delay_ms);

                    } else if (s_connect_fail_count >= 5) {
                        retry_delay_ms = 30000;
                        s_connect_fail_count = 0;

                        ESP_LOGW(TAG,
                                "Plusieurs échecs BLE : nouveau scan dans 30 secondes");

                    } else {
                        ESP_LOGW(TAG,
                                "Déconnexion avant READY : nouveau scan dans 15 secondes");
                    }

                                        vTaskDelay(pdMS_TO_TICKS(retry_delay_ms));
                                        gopro_ble_start_scan();

                                        return 0;
                                    }

                                    /*
                                    * Résultat de la demande de sécurité/pairing BLE.
                                    *
                                    * Ce bloc est indispensable :
                                    * sans lui, s_security_ok ne passe jamais à true
                                    * et la découverte des services GATT ne démarre jamais.
                                    */
                                    case BLE_GAP_EVENT_ENC_CHANGE: {
                                        if (event->enc_change.status == 0) {
                                            ESP_LOGW(TAG,
                                                    "Sécurité BLE activée / pairing OK");

                                            s_security_ok = true;
                                            s_last_security_fail_status = 0;
                                            s_security_repeated_count = 0;

                                            gopro_log_security_state(
                                                "après ENC_CHANGE OK"
                                            );

                                            ESP_LOGW(TAG,
                                                    "Sécurité OK -> découverte services GATT...");

                                            int rc = ble_gattc_disc_all_svcs(
                                                s_conn_handle,
                                                gopro_on_service_discovered,
                                                NULL
                                            );

                                            if (rc != 0) {
                                                ESP_LOGE(TAG,
                                                        "Erreur ble_gattc_disc_all_svcs rc=%d",
                                                        rc);
                                            }

                                        } else {
                                            ESP_LOGW(TAG,
                                                    "Échec sécurité BLE, status=%d",
                                                    event->enc_change.status);

                                            s_security_ok = false;
                                            s_last_security_fail_status =
                                                event->enc_change.status;

                                            if (event->enc_change.status ==
                                                GOPRO_BLE_SM_PEER_REPEATED) {

                                                s_security_repeated_count++;

                                                ESP_LOGW(
                                                    TAG,
                                                    "Erreur 1289 / 0x0509 : "
                                                    "pairing redemandé trop vite, count=%d",
                                                    s_security_repeated_count
                                                );
                                            }
                                        }

                                        return 0;
                                    }

                                    /*
                                    * La GoPro demande de recommencer un pairing.
                                    */
                                    case BLE_GAP_EVENT_REPEAT_PAIRING:
                                        ESP_LOGW(TAG,
                                                "Repeat pairing demandé par la GoPro");

                                        return BLE_GAP_REPEAT_PAIRING_RETRY;

                                    default:
                                        return 0;
                                }

                                /*
                                * Fin du switch(event->type).
                                */
                                return 0;
                            }

                    /*
                    * Cette fonction est maintenant bien en dehors de gopro_gap_event().
                    */
bool gopro_ble_is_ready(void)
{
    return s_gopro_ready;
}
    static void gopro_ble_start_scan(void)
    {
        struct ble_gap_disc_params scan_params;
        memset(&scan_params, 0, sizeof(scan_params));

        scan_params.filter_duplicates = 1;
        scan_params.passive = 0;
        scan_params.itvl = 0x50;
        scan_params.window = 0x30;
        scan_params.filter_policy = 0;
        scan_params.limited = 0;

        int rc = ble_gap_disc(
            s_own_addr_type,
            BLE_HS_FOREVER,
            &scan_params,
            gopro_gap_event,
            NULL
        );

        if (rc != 0) {
            ESP_LOGE(TAG, "Erreur ble_gap_disc rc=%d", rc);
        } else {
            ESP_LOGW(TAG, "Scan BLE démarré : recherche GoPro / service FEA6");
        }
    }

    static void gopro_ble_on_reset(int reason)
    {
        ESP_LOGE(TAG, "Reset BLE host, reason=%d", reason);
    }

    static void gopro_ble_on_sync(void)
    {
        int rc;

        rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
        if (rc != 0) {
            ESP_LOGE(TAG, "Erreur ble_hs_id_infer_auto rc=%d", rc);
            return;
        }

        ESP_LOGW(TAG, "BLE host synchronisé, démarrage scan");
        gopro_ble_start_scan();
    }

    static void gopro_ble_host_task(void *param)
    {
        ESP_LOGI(TAG, "NimBLE host task démarrée");

        nimble_port_run();

        nimble_port_freertos_deinit();
    }

    esp_err_t gopro_ble_init(void)
    {
        if (s_ble_initialized) {
            ESP_LOGW(TAG, "NimBLE déjà initialisé, on ne relance pas gopro_ble_init()");
            return ESP_OK;
        }

        ESP_LOGW(TAG, "Initialisation NimBLE GoPro scanner");

        ESP_LOGW(TAG, "Codes NimBLE: ENOTSUP=%d EALREADY=%d EBUSY=%d ENOTCONN=%d",
            BLE_HS_ENOTSUP,
            BLE_HS_EALREADY,
            BLE_HS_EBUSY,
            BLE_HS_ENOTCONN);

    #ifdef CONFIG_BT_NIMBLE_SECURITY_ENABLE
        ESP_LOGW(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SECURITY_ENABLE = ON");
    #else
        ESP_LOGE(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SECURITY_ENABLE = OFF");
    #endif
    
    #ifdef CONFIG_BT_NIMBLE_NVS_PERSIST
        ESP_LOGW(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_NVS_PERSIST = ON");
    #else
        ESP_LOGE(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_NVS_PERSIST = OFF");
    #endif

    #ifdef CONFIG_BT_NIMBLE_SM_LEGACY
        ESP_LOGW(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SM_LEGACY = ON");
    #else
        ESP_LOGE(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SM_LEGACY = OFF");
    #endif

    #ifdef CONFIG_BT_NIMBLE_SM_SC
        ESP_LOGW(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SM_SC = ON");
    #else
        ESP_LOGE(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_SM_SC = OFF");
    #endif

    #ifdef CONFIG_BT_NIMBLE_LL_CFG_FEAT_LE_ENCRYPTION
        ESP_LOGW(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_LL_CFG_FEAT_LE_ENCRYPTION = ON");
    #else
        ESP_LOGE(TAG, "SDKCONFIG: CONFIG_BT_NIMBLE_LL_CFG_FEAT_LE_ENCRYPTION = OFF");
    #endif


        int rc = nimble_port_init();
        if (rc != 0) {
            ESP_LOGE(TAG, "nimble_port_init failed rc=%d", rc);
            return ESP_FAIL;
        }

        ble_hs_cfg.reset_cb = gopro_ble_on_reset;
        ble_hs_cfg.sync_cb = gopro_ble_on_sync;

        /*
        * Configuration sécurité BLE pour appairage avec la GoPro.
        * L'ESP32 n'a pas d'écran ni clavier, donc NO_IO.
        */
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
        ble_hs_cfg.sm_bonding = 1;
        ble_hs_cfg.sm_mitm = 0;
        ble_hs_cfg.sm_sc = 1;
        ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

        ble_svc_gap_init();
        ble_svc_gatt_init();
        ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
        ble_store_config_init();

        rc = ble_svc_gap_device_name_set("ESP32-GoPro-Central");
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_svc_gap_device_name_set rc=%d", rc);
        }

        nimble_port_freertos_init(gopro_ble_host_task);
        s_ble_initialized = true;

        return ESP_OK;
    }

    bool gopro_ble_is_connected(void)
    {
        return s_ble_connected;
    }

    esp_err_t gopro_ble_request_wifi_reconnect(void)
{
    if (!s_ble_connected || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "RECOVERY WIFI impossible : BLE non connecté");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_gopro_ready) {
        ESP_LOGW(TAG, "RECOVERY WIFI impossible : GoPro pas ready");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_net_cmd_handle == 0 || !s_net_notify_enabled) {
        ESP_LOGW(TAG, "RECOVERY WIFI impossible : GP-0091/GP-0092 pas prêts");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "RECOVERY WIFI : demande reconnexion Wi-Fi via BLE");

    s_wifi_connection_done = false;
    s_wifi_scan_sent = false;
    s_get_ap_entries_sent = false;
    s_connect_new_sent = false;

    s_last_scan_id = -1;
    s_last_total_entries = 0;

    s_net_rx_len = 0;
    s_net_rx_expected_len = 0;
    s_net_rx_in_progress = false;

    gopro_try_start_wifi_scan();

    return ESP_OK;
}
esp_err_t gopro_ble_force_shutter_off(void)
{
    ESP_LOGW(TAG, "RECOVERY : demande Shutter OFF publique");

    return gopro_send_shutter_off();
}

    esp_err_t gopro_ble_start_livestream(void)
{
    ESP_LOGW(TAG, "gopro_ble_start_livestream() : SetLivestreamMode puis polling status");

    if (!s_ble_connected) {
        ESP_LOGW(TAG, "Livestream impossible : BLE non connecté");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_gopro_ready) {
        ESP_LOGW(TAG, "Livestream impossible : GoPro pas ready");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_cmd_handle == 0 || s_rsp_handle == 0) {
        ESP_LOGW(TAG, "Livestream impossible : GP-0072/GP-0073 incomplets");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_query_handle == 0 || s_query_rsp_handle == 0 || !s_query_notify_enabled) {
        ESP_LOGW(TAG, "Livestream impossible : GP-0076/GP-0077 query pas prêts");
        return ESP_ERR_INVALID_STATE;
    }
    gopro_reset_livestream_state();

    return gopro_send_set_livestream_mode();
}

    esp_err_t gopro_ble_stop_livestream(void)
    {
        ESP_LOGW(TAG, "gopro_ble_stop_livestream() pas encore implémenté");
        return ESP_ERR_NOT_SUPPORTED;
    }