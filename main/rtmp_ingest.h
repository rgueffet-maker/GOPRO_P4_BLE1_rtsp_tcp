#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Démarre un serveur RTMP de publication minimal sur 0.0.0.0:port.
 * Une seule GoPro peut publier à la fois.
 */
esp_err_t rtmp_ingest_start(uint16_t port);

/** Arrête le serveur et ferme la connexion RTMP en cours. */
void rtmp_ingest_stop(void);

/** true lorsque la socket d'écoute RTMP est prête. */
bool rtmp_ingest_is_ready(void);

/** true après réception de la commande RTMP publish. */
bool rtmp_ingest_is_publishing(void);

#ifdef __cplusplus
}
#endif
