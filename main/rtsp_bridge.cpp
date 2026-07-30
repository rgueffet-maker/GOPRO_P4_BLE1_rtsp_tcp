#include "rtsp_bridge.h"

#include <cstring>
#include <cstdio>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "media_lib_adapter.h"
#include "esp_rtsp.h"

static const char *TAG_RTSP = "RTSP_BRIDGE_TCP";

/*
 * Taille maximale d'une access unit H.264.
 *
 * Elle correspond au buffer H.264 de 384 Ko utilisé dans le main.
 */
#define RTSP_FRAME_MAX_SIZE (1024 * 1024)

/*
 * Serveur officiel esp_media_protocols.
 */
static esp_rtsp_handle_t s_rtsp_server = nullptr;

/*
 * Dernière access unit H.264 reçue depuis le main.
 *
 * Le serveur Espressif fonctionne avec un callback :
 * il demande une nouvelle image lorsque le client RTSP en a besoin.
 */
static uint8_t *s_frame_buffer = nullptr;
static size_t s_frame_len = 0;
static bool s_frame_ready = false;

static SemaphoreHandle_t s_frame_mutex = nullptr;

/*
 * Indique qu'un client a envoyé PLAY.
 */
static volatile bool s_client_playing = false;

/*
 * Sert à fabriquer des timestamps vidéo en millisecondes.
 */
static uint64_t s_first_pts_ms = 0;

/*
 * Les chaînes doivent rester valides après rtsp_bridge_start().
 */
static char s_local_ip[16] = "0.0.0.0";
static char s_rtsp_uri[80] = {0};

/*
 * Structures gardées en global pour garantir leur durée de vie.
 */
static esp_rtsp_video_info_t s_video_info = {};
static esp_rtsp_data_cb_t s_data_callbacks = {};
static esp_rtsp_config_t s_rtsp_config = {};

/*
 * Retourne un timestamp relatif en millisecondes.
 */
static uint32_t rtsp_get_pts_ms(void)
{
    uint64_t now_ms =
        static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;

    if (s_first_pts_ms == 0) {
        s_first_pts_ms = now_ms;
        return 0;
    }

    return static_cast<uint32_t>(now_ms - s_first_pts_ms);
}

/*
 * Événements RTSP :
 *
 * SETUP    : le client choisit le transport
 * PLAY     : le client demande la vidéo
 * TEARDOWN : le client ferme la session
 */
static int rtsp_state_handler(esp_rtsp_state_t state, void *ctx)
{
    (void)ctx;

    switch (state) {
    case RTSP_STATE_SETUP:
        ESP_LOGI(TAG_RTSP, "Client RTSP configure");
        break;

    case RTSP_STATE_PLAY:
        s_client_playing = true;
        s_first_pts_ms = 0;

        ESP_LOGW(
            TAG_RTSP,
            "Client RTSP en lecture - transport TCP autorise"
        );
        break;

    case RTSP_STATE_TEARDOWN:
        s_client_playing = false;
        s_first_pts_ms = 0;

        ESP_LOGW(TAG_RTSP, "Client RTSP deconnecte");
        break;

    default:
        break;
    }

    return ESP_OK;
}

/*
 * Callback appelé par esp_media_protocols lorsqu'il veut
 * récupérer une nouvelle access unit H.264.
 */
static int rtsp_send_video_callback(
    unsigned char *data,
    unsigned int *len,
    uint32_t *pts,
    void *ctx)
{
    (void)ctx;

    if (data == nullptr ||
        len == nullptr ||
        pts == nullptr ||
        s_frame_mutex == nullptr ||
        s_frame_buffer == nullptr) {

        if (len != nullptr) {
            *len = 0;
        }

        return ESP_FAIL;
    }

    /*
     * On n'attend pas longtemps afin de ne pas bloquer
     * la tâche réseau RTSP.
     */
    if (xSemaphoreTake(
            s_frame_mutex,
            pdMS_TO_TICKS(20)
        ) != pdTRUE) {

        *len = 0;
        return ESP_FAIL;
    }

    if (!s_frame_ready ||
        s_frame_len == 0 ||
        s_frame_len > RTSP_FRAME_MAX_SIZE) {

        *len = 0;

        xSemaphoreGive(s_frame_mutex);
        return ESP_FAIL;
    }

    /*
     * La bibliothèque a réservé un buffer correspondant à
     * s_video_info.len, donc jusqu'à RTSP_FRAME_MAX_SIZE.
     */
    std::memcpy(
        data,
        s_frame_buffer,
        s_frame_len
    );

    *len = static_cast<unsigned int>(s_frame_len);
    *pts = rtsp_get_pts_ms();

    /*
     * L'image est consommée.
     * La prochaine image H.264 remplacera celle-ci.
     */
    s_frame_ready = false;

    xSemaphoreGive(s_frame_mutex);

    return ESP_OK;
}

extern "C" void rtsp_bridge_start(const char *ip)
{
    if (s_rtsp_server != nullptr) {
        ESP_LOGW(TAG_RTSP, "Serveur RTSP deja demarre");
        return;
    }

    const char *selected_ip =
        (ip != nullptr && ip[0] != '\0')
        ? ip
        : "0.0.0.0";

    std::snprintf(
        s_local_ip,
        sizeof(s_local_ip),
        "%s",
        selected_ip
    );

    std::snprintf(
        s_rtsp_uri,
        sizeof(s_rtsp_uri),
        "rtsp://%s:8554/stream",
        selected_ip
    );

    /*
     * Installe l'adaptateur système utilisé par
     * esp_media_protocols.
     */
    media_lib_add_default_adapter();

    s_frame_mutex = xSemaphoreCreateMutex();

    if (s_frame_mutex == nullptr) {
        ESP_LOGE(TAG_RTSP, "Creation mutex RTSP impossible");
        return;
    }

    s_frame_buffer = static_cast<uint8_t *>(
        heap_caps_malloc(
            RTSP_FRAME_MAX_SIZE,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        )
    );

    if (s_frame_buffer == nullptr) {
        ESP_LOGE(
            TAG_RTSP,
            "Allocation PSRAM RTSP impossible : %u octets",
            static_cast<unsigned int>(RTSP_FRAME_MAX_SIZE)
        );

        vSemaphoreDelete(s_frame_mutex);
        s_frame_mutex = nullptr;
        return;
    }

    /*
     * Description du flux H.264 envoyé par la GoPro.
     */
    std::memset(
        &s_video_info,
        0,
        sizeof(s_video_info)
    );

    s_video_info.vcodec = RTSP_VCODEC_H264;
    s_video_info.width = 1280;
    s_video_info.height = 720;
    s_video_info.fps = 30;
    s_video_info.len = RTSP_FRAME_MAX_SIZE;

    /*
     * Callback permettant au serveur de récupérer les images.
     */
    std::memset(
        &s_data_callbacks,
        0,
        sizeof(s_data_callbacks)
    );

    s_data_callbacks.send_video =
        rtsp_send_video_callback;

    /*
     * Configuration du serveur RTSP.
     */
    std::memset(
        &s_rtsp_config,
        0,
        sizeof(s_rtsp_config)
    );

    s_rtsp_config.ctx = nullptr;

    s_rtsp_config.video_enable = true;
    s_rtsp_config.audio_enable = false;

    /*
     * Chemin accessible avec :
     * rtsp://IP_ESP32:8554/stream
     */
    s_rtsp_config.uri = s_rtsp_uri;

    s_rtsp_config.local_port = 8554;
    s_rtsp_config.local_addr = s_local_ip;

    s_rtsp_config.stack_size = 10 * 1024;
    s_rtsp_config.task_prio = 5;

    s_rtsp_config.mode = RTSP_SERVER;
    s_rtsp_config.video_info = &s_video_info;
    s_rtsp_config.data_cb = &s_data_callbacks;
    s_rtsp_config.state = rtsp_state_handler;

    /*
     * Ligne importante pour le test demandé par ton tuteur.
     *
     * Le serveur officiel peut gérer RTP interleaved sur la
     * connexion RTSP TCP.
     */
    s_rtsp_config.trans = RTSP_TRANSPORT_TCP;

    s_rtsp_server =
        esp_rtsp_server_start(&s_rtsp_config);

    if (s_rtsp_server == nullptr) {
        ESP_LOGE(TAG_RTSP, "Echec demarrage serveur RTSP TCP");

        heap_caps_free(s_frame_buffer);
        s_frame_buffer = nullptr;

        vSemaphoreDelete(s_frame_mutex);
        s_frame_mutex = nullptr;

        return;
    }

    ESP_LOGW(
        TAG_RTSP,
        "Serveur RTSP TCP demarre : %s",
        s_rtsp_uri
    );
}

extern "C" bool rtsp_bridge_has_clients(void)
{
    return s_rtsp_server != nullptr &&
           s_client_playing;
}

extern "C" void rtsp_bridge_send_h264_au(
    const uint8_t *data,
    size_t len)
{
    if (s_rtsp_server == nullptr ||
        s_frame_mutex == nullptr ||
        s_frame_buffer == nullptr ||
        data == nullptr ||
        len == 0) {

        return;
    }

    if (!s_client_playing) {
        return;
    }

    if (len > RTSP_FRAME_MAX_SIZE) {
        ESP_LOGW(
            TAG_RTSP,
            "Frame H264 trop grande : %u > %u",
            static_cast<unsigned int>(len),
            static_cast<unsigned int>(RTSP_FRAME_MAX_SIZE)
        );

        return;
    }

    /*
     * Une seule image est gardée :
     * si le client TCP est plus lent, la nouvelle image remplace
     * l'ancienne au lieu d'accumuler une longue latence.
     */
    if (xSemaphoreTake(
            s_frame_mutex,
            pdMS_TO_TICKS(20)
        ) != pdTRUE) {

        return;
    }

    std::memcpy(
        s_frame_buffer,
        data,
        len
    );

    s_frame_len = len;
    s_frame_ready = true;

    xSemaphoreGive(s_frame_mutex);
}