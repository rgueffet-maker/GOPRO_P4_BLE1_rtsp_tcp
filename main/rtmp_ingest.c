#include "rtmp_ingest.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

#include "rtsp_bridge.h"

#define RTMP_DEFAULT_CHUNK_SIZE       128U
#define RTMP_OUTPUT_CHUNK_SIZE        4096U
#define RTMP_ACK_WINDOW               5000000U
#define RTMP_MAX_CHUNK_STREAMS        128U
#define RTMP_MAX_MESSAGE_SIZE         (1024U * 1024U)
#define RTMP_SERVER_TASK_STACK        (14U * 1024U)
#define RTMP_SERVER_TASK_PRIORITY     6
#define RTMP_LISTEN_BACKLOG           1
#define RTMP_SPS_MAX_SIZE             512U
#define RTMP_PPS_MAX_SIZE             256U

#define RTMP_MSG_SET_CHUNK_SIZE       1U
#define RTMP_MSG_ABORT                2U
#define RTMP_MSG_ACK                  3U
#define RTMP_MSG_USER_CONTROL         4U
#define RTMP_MSG_WINDOW_ACK_SIZE      5U
#define RTMP_MSG_SET_PEER_BANDWIDTH   6U
#define RTMP_MSG_AUDIO                8U
#define RTMP_MSG_VIDEO                9U
#define RTMP_MSG_AMF3_DATA            15U
#define RTMP_MSG_AMF3_COMMAND         17U
#define RTMP_MSG_AMF0_DATA            18U
#define RTMP_MSG_AMF0_COMMAND         20U

#define AMF0_NUMBER                   0x00U
#define AMF0_BOOLEAN                  0x01U
#define AMF0_STRING                   0x02U
#define AMF0_OBJECT                   0x03U
#define AMF0_NULL                     0x05U
#define AMF0_UNDEFINED                0x06U
#define AMF0_ECMA_ARRAY               0x08U
#define AMF0_OBJECT_END               0x09U

static const char *TAG = "RTMP_INGEST";

static TaskHandle_t s_server_task = NULL;
static volatile bool s_running = false;
static volatile bool s_ready = false;
static volatile bool s_publishing = false;
static volatile int s_listen_fd = -1;
static volatile int s_client_fd = -1;
static uint16_t s_listen_port = 1935;

typedef struct {
    bool valid;
    bool extended_timestamp;
    uint8_t last_fmt;
    uint32_t timestamp;
    uint32_t timestamp_delta;
    uint32_t message_length;
    uint8_t message_type;
    uint32_t message_stream_id;
    uint32_t received;
    uint8_t *buffer;
    size_t capacity;
} rtmp_chunk_stream_t;

typedef struct {
    int fd;
    uint32_t input_chunk_size;
    uint32_t output_chunk_size;
    uint32_t acknowledgement_window;
    uint32_t last_acknowledged;
    uint64_t bytes_received;
    rtmp_chunk_stream_t streams[RTMP_MAX_CHUNK_STREAMS];

    uint8_t nalu_length_size;
    uint8_t sps[RTMP_SPS_MAX_SIZE];
    size_t sps_len;
    uint8_t pps[RTMP_PPS_MAX_SIZE];
    size_t pps_len;

    uint8_t *annexb_buffer;
    size_t annexb_capacity;

    uint32_t video_message_count;
    uint32_t access_unit_count;
} rtmp_client_t;

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t length;
    bool ok;
} byte_writer_t;

static uint16_t read_be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static uint32_t read_be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) |
           ((uint32_t)p[1] << 8) |
           (uint32_t)p[2];
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static uint32_t read_le32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8) |
           (uint32_t)p[0];
}

static void write_be16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void write_be24(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 16);
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)value;
}

static void write_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void write_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void close_socket_safely(volatile int *fd_ptr)
{
    int fd = *fd_ptr;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        *fd_ptr = -1;
    }
}

static bool send_all(int fd, const uint8_t *data, size_t length)
{
    size_t sent = 0;

    while (sent < length && s_running) {
        int result = send(fd, data + sent, length - sent, 0);

        if (result > 0) {
            sent += (size_t)result;
            continue;
        }

        if (result < 0 && errno == EINTR) {
            continue;
        }

        return false;
    }

    return sent == length;
}

static bool receive_all(rtmp_client_t *client, uint8_t *data, size_t length)
{
    size_t received = 0;

    while (received < length && s_running) {
        int result = recv(client->fd, data + received, length - received, 0);

        if (result > 0) {
            received += (size_t)result;
            client->bytes_received += (uint64_t)result;
            continue;
        }

        if (result < 0 && errno == EINTR) {
            continue;
        }

        return false;
    }

    return received == length;
}

static uint8_t *allocate_stream_buffer(size_t size)
{
    uint8_t *buffer = NULL;

    if (size == 0) {
        return NULL;
    }

    buffer = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        buffer = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }

    return buffer;
}

static bool ensure_stream_capacity(rtmp_chunk_stream_t *stream, size_t required)
{
    if (required <= stream->capacity && stream->buffer != NULL) {
        return true;
    }

    uint8_t *new_buffer = allocate_stream_buffer(required);
    if (new_buffer == NULL) {
        ESP_LOGE(TAG, "Allocation RTMP impossible : %u octets",
                 (unsigned)required);
        return false;
    }

    free(stream->buffer);
    stream->buffer = new_buffer;
    stream->capacity = required;
    return true;
}

static bool ensure_annexb_capacity(rtmp_client_t *client, size_t required)
{
    if (required <= client->annexb_capacity && client->annexb_buffer != NULL) {
        return true;
    }

    uint8_t *new_buffer = allocate_stream_buffer(required);
    if (new_buffer == NULL) {
        ESP_LOGE(TAG, "Allocation buffer H.264 impossible : %u octets",
                 (unsigned)required);
        return false;
    }

    free(client->annexb_buffer);
    client->annexb_buffer = new_buffer;
    client->annexb_capacity = required;
    return true;
}

static void free_client_buffers(rtmp_client_t *client)
{
    for (size_t i = 0; i < RTMP_MAX_CHUNK_STREAMS; ++i) {
        free(client->streams[i].buffer);
        client->streams[i].buffer = NULL;
        client->streams[i].capacity = 0;
    }

    free(client->annexb_buffer);
    client->annexb_buffer = NULL;
    client->annexb_capacity = 0;
}

static bool rtmp_send_message(rtmp_client_t *client,
                              uint8_t chunk_stream_id,
                              uint8_t message_type,
                              uint32_t message_stream_id,
                              uint32_t timestamp,
                              const uint8_t *payload,
                              size_t payload_len)
{
    if (chunk_stream_id < 2 || chunk_stream_id >= 64 || payload_len > 0xFFFFFFU) {
        return false;
    }

    uint8_t header[16];
    size_t header_len = 0;
    bool use_extended_timestamp = timestamp >= 0xFFFFFFU;
    uint32_t timestamp_field = use_extended_timestamp ? 0xFFFFFFU : timestamp;

    header[header_len++] = chunk_stream_id;
    write_be24(&header[header_len], timestamp_field);
    header_len += 3;
    write_be24(&header[header_len], (uint32_t)payload_len);
    header_len += 3;
    header[header_len++] = message_type;
    write_le32(&header[header_len], message_stream_id);
    header_len += 4;

    if (use_extended_timestamp) {
        write_be32(&header[header_len], timestamp);
        header_len += 4;
    }

    if (!send_all(client->fd, header, header_len)) {
        return false;
    }

    size_t offset = 0;
    size_t first_size = payload_len < client->output_chunk_size
                            ? payload_len
                            : client->output_chunk_size;

    if (first_size > 0 && !send_all(client->fd, payload, first_size)) {
        return false;
    }
    offset += first_size;

    while (offset < payload_len) {
        uint8_t continuation[5];
        size_t continuation_len = 0;

        continuation[continuation_len++] = (uint8_t)(0xC0U | chunk_stream_id);
        if (use_extended_timestamp) {
            write_be32(&continuation[continuation_len], timestamp);
            continuation_len += 4;
        }

        if (!send_all(client->fd, continuation, continuation_len)) {
            return false;
        }

        size_t remaining = payload_len - offset;
        size_t chunk_len = remaining < client->output_chunk_size
                               ? remaining
                               : client->output_chunk_size;

        if (!send_all(client->fd, payload + offset, chunk_len)) {
            return false;
        }
        offset += chunk_len;
    }

    return true;
}

static bool send_set_chunk_size(rtmp_client_t *client, uint32_t chunk_size)
{
    uint8_t payload[4];
    write_be32(payload, chunk_size & 0x7FFFFFFFU);

    if (!rtmp_send_message(client,
                           2,
                           RTMP_MSG_SET_CHUNK_SIZE,
                           0,
                           0,
                           payload,
                           sizeof(payload))) {
        return false;
    }

    client->output_chunk_size = chunk_size;
    return true;
}

static bool send_window_ack_size(rtmp_client_t *client, uint32_t window_size)
{
    uint8_t payload[4];
    write_be32(payload, window_size);

    return rtmp_send_message(client,
                             2,
                             RTMP_MSG_WINDOW_ACK_SIZE,
                             0,
                             0,
                             payload,
                             sizeof(payload));
}

static bool send_peer_bandwidth(rtmp_client_t *client,
                                uint32_t window_size,
                                uint8_t limit_type)
{
    uint8_t payload[5];
    write_be32(payload, window_size);
    payload[4] = limit_type;

    return rtmp_send_message(client,
                             2,
                             RTMP_MSG_SET_PEER_BANDWIDTH,
                             0,
                             0,
                             payload,
                             sizeof(payload));
}

static bool send_acknowledgement(rtmp_client_t *client, uint32_t sequence)
{
    uint8_t payload[4];
    write_be32(payload, sequence);

    return rtmp_send_message(client,
                             2,
                             RTMP_MSG_ACK,
                             0,
                             0,
                             payload,
                             sizeof(payload));
}

static bool send_user_control(rtmp_client_t *client,
                              uint16_t event_type,
                              uint32_t event_data)
{
    uint8_t payload[6];
    write_be16(payload, event_type);
    write_be32(payload + 2, event_data);

    return rtmp_send_message(client,
                             2,
                             RTMP_MSG_USER_CONTROL,
                             0,
                             0,
                             payload,
                             sizeof(payload));
}

static void writer_put_u8(byte_writer_t *writer, uint8_t value)
{
    if (!writer->ok || writer->length >= writer->capacity) {
        writer->ok = false;
        return;
    }
    writer->data[writer->length++] = value;
}

static void writer_put_bytes(byte_writer_t *writer,
                             const uint8_t *data,
                             size_t length)
{
    if (!writer->ok || data == NULL || writer->length + length > writer->capacity) {
        writer->ok = false;
        return;
    }

    memcpy(writer->data + writer->length, data, length);
    writer->length += length;
}

static void amf0_put_string(byte_writer_t *writer, const char *value)
{
    size_t length = strlen(value);
    if (length > UINT16_MAX) {
        writer->ok = false;
        return;
    }

    writer_put_u8(writer, AMF0_STRING);
    uint8_t size_bytes[2];
    write_be16(size_bytes, (uint16_t)length);
    writer_put_bytes(writer, size_bytes, sizeof(size_bytes));
    writer_put_bytes(writer, (const uint8_t *)value, length);
}

static void amf0_put_number(byte_writer_t *writer, double value)
{
    union {
        double number;
        uint64_t bits;
    } conversion;

    conversion.number = value;

    writer_put_u8(writer, AMF0_NUMBER);
    for (int shift = 56; shift >= 0; shift -= 8) {
        writer_put_u8(writer, (uint8_t)(conversion.bits >> shift));
    }
}

static void amf0_put_null(byte_writer_t *writer)
{
    writer_put_u8(writer, AMF0_NULL);
}

static void amf0_put_object_start(byte_writer_t *writer)
{
    writer_put_u8(writer, AMF0_OBJECT);
}

static void amf0_put_named_key(byte_writer_t *writer, const char *name)
{
    size_t length = strlen(name);
    if (length > UINT16_MAX) {
        writer->ok = false;
        return;
    }

    uint8_t size_bytes[2];
    write_be16(size_bytes, (uint16_t)length);
    writer_put_bytes(writer, size_bytes, sizeof(size_bytes));
    writer_put_bytes(writer, (const uint8_t *)name, length);
}

static void amf0_put_named_string(byte_writer_t *writer,
                                  const char *name,
                                  const char *value)
{
    amf0_put_named_key(writer, name);
    amf0_put_string(writer, value);
}

static void amf0_put_named_number(byte_writer_t *writer,
                                  const char *name,
                                  double value)
{
    amf0_put_named_key(writer, name);
    amf0_put_number(writer, value);
}

static void amf0_put_object_end(byte_writer_t *writer)
{
    writer_put_u8(writer, 0x00);
    writer_put_u8(writer, 0x00);
    writer_put_u8(writer, AMF0_OBJECT_END);
}

static bool amf0_read_string(const uint8_t *data,
                             size_t length,
                             size_t *offset,
                             char *output,
                             size_t output_size)
{
    if (data == NULL || offset == NULL || output == NULL || output_size == 0) {
        return false;
    }

    if (*offset + 3 > length || data[*offset] != AMF0_STRING) {
        return false;
    }

    uint16_t string_length = read_be16(data + *offset + 1);
    *offset += 3;

    if (*offset + string_length > length) {
        return false;
    }

    size_t copy_length = string_length;
    if (copy_length >= output_size) {
        copy_length = output_size - 1;
    }

    memcpy(output, data + *offset, copy_length);
    output[copy_length] = '\0';
    *offset += string_length;
    return true;
}

static bool amf0_read_number(const uint8_t *data,
                             size_t length,
                             size_t *offset,
                             double *value)
{
    if (data == NULL || offset == NULL || value == NULL) {
        return false;
    }

    if (*offset + 9 > length || data[*offset] != AMF0_NUMBER) {
        return false;
    }

    uint64_t bits = 0;
    for (size_t i = 0; i < 8; ++i) {
        bits = (bits << 8) | data[*offset + 1 + i];
    }

    union {
        uint64_t bits;
        double number;
    } conversion;
    conversion.bits = bits;
    *value = conversion.number;
    *offset += 9;
    return true;
}

static bool send_connect_result(rtmp_client_t *client, double transaction_id)
{
    uint8_t payload[1024];
    byte_writer_t writer = {
        .data = payload,
        .capacity = sizeof(payload),
        .length = 0,
        .ok = true,
    };

    amf0_put_string(&writer, "_result");
    amf0_put_number(&writer, transaction_id);

    amf0_put_object_start(&writer);
    amf0_put_named_string(&writer, "fmsVer", "FMS/3,5,7,7009");
    amf0_put_named_number(&writer, "capabilities", 31.0);
    amf0_put_object_end(&writer);

    amf0_put_object_start(&writer);
    amf0_put_named_string(&writer, "level", "status");
    amf0_put_named_string(&writer, "code", "NetConnection.Connect.Success");
    amf0_put_named_string(&writer, "description", "Connection succeeded.");
    amf0_put_named_number(&writer, "objectEncoding", 0.0);
    amf0_put_object_end(&writer);

    return writer.ok &&
           rtmp_send_message(client,
                             3,
                             RTMP_MSG_AMF0_COMMAND,
                             0,
                             0,
                             payload,
                             writer.length);
}

static bool send_simple_result(rtmp_client_t *client,
                               double transaction_id,
                               bool include_stream_id)
{
    uint8_t payload[256];
    byte_writer_t writer = {
        .data = payload,
        .capacity = sizeof(payload),
        .length = 0,
        .ok = true,
    };

    amf0_put_string(&writer, "_result");
    amf0_put_number(&writer, transaction_id);
    amf0_put_null(&writer);

    if (include_stream_id) {
        amf0_put_number(&writer, 1.0);
    } else {
        writer_put_u8(&writer, AMF0_UNDEFINED);
    }

    return writer.ok &&
           rtmp_send_message(client,
                             3,
                             RTMP_MSG_AMF0_COMMAND,
                             0,
                             0,
                             payload,
                             writer.length);
}

static bool send_publish_status(rtmp_client_t *client,
                                uint32_t message_stream_id,
                                const char *code,
                                const char *description)
{
    uint8_t payload[768];
    byte_writer_t writer = {
        .data = payload,
        .capacity = sizeof(payload),
        .length = 0,
        .ok = true,
    };

    amf0_put_string(&writer, "onStatus");
    amf0_put_number(&writer, 0.0);
    amf0_put_null(&writer);
    amf0_put_object_start(&writer);
    amf0_put_named_string(&writer, "level", "status");
    amf0_put_named_string(&writer, "code", code);
    amf0_put_named_string(&writer, "description", description);
    amf0_put_named_string(&writer, "details", "test");
    amf0_put_object_end(&writer);

    return writer.ok &&
           rtmp_send_message(client,
                             5,
                             RTMP_MSG_AMF0_COMMAND,
                             message_stream_id,
                             0,
                             payload,
                             writer.length);
}

static bool perform_handshake(rtmp_client_t *client)
{
    uint8_t c0c1[1537];
    uint8_t c2[1536];
    uint8_t s0s1s2[3073];

    if (!receive_all(client, c0c1, sizeof(c0c1))) {
        ESP_LOGW(TAG, "Handshake RTMP : C0/C1 incomplet");
        return false;
    }

    if (c0c1[0] != 3) {
        ESP_LOGW(TAG, "Version RTMP non supportée : %u", c0c1[0]);
        return false;
    }

    memset(s0s1s2, 0, sizeof(s0s1s2));
    s0s1s2[0] = 3;

    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    write_be32(&s0s1s2[1], now_ms);
    write_be32(&s0s1s2[5], 0);

    for (size_t i = 9; i < 1537; i += 4) {
        uint32_t random_value = esp_random();
        size_t remaining = 1537 - i;
        size_t to_copy = remaining < sizeof(random_value)
                             ? remaining
                             : sizeof(random_value);
        memcpy(&s0s1s2[i], &random_value, to_copy);
    }

    memcpy(&s0s1s2[1537], &c0c1[1], 1536);

    if (!send_all(client->fd, s0s1s2, sizeof(s0s1s2))) {
        ESP_LOGW(TAG, "Handshake RTMP : S0/S1/S2 non envoyé");
        return false;
    }

    if (!receive_all(client, c2, sizeof(c2))) {
        ESP_LOGW(TAG, "Handshake RTMP : C2 incomplet");
        return false;
    }

    client->bytes_received = 0;
    client->last_acknowledged = 0;

    ESP_LOGW(TAG, "Handshake RTMP terminé");
    return true;
}

static esp_err_t parse_avc_sequence_header(rtmp_client_t *client,
                                            const uint8_t *data,
                                            size_t length)
{
    if (length < 7 || data[0] != 1) {
        return ESP_ERR_INVALID_SIZE;
    }

    client->nalu_length_size = (uint8_t)((data[4] & 0x03U) + 1U);
    uint8_t sps_count = data[5] & 0x1FU;
    size_t offset = 6;

    client->sps_len = 0;
    client->pps_len = 0;

    for (uint8_t i = 0; i < sps_count; ++i) {
        if (offset + 2 > length) {
            return ESP_ERR_INVALID_SIZE;
        }

        uint16_t sps_len = read_be16(data + offset);
        offset += 2;

        if (offset + sps_len > length) {
            return ESP_ERR_INVALID_SIZE;
        }

        if (client->sps_len == 0 && sps_len <= sizeof(client->sps)) {
            memcpy(client->sps, data + offset, sps_len);
            client->sps_len = sps_len;
        }

        offset += sps_len;
    }

    if (offset + 1 > length) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t pps_count = data[offset++];

    for (uint8_t i = 0; i < pps_count; ++i) {
        if (offset + 2 > length) {
            return ESP_ERR_INVALID_SIZE;
        }

        uint16_t pps_len = read_be16(data + offset);
        offset += 2;

        if (offset + pps_len > length) {
            return ESP_ERR_INVALID_SIZE;
        }

        if (client->pps_len == 0 && pps_len <= sizeof(client->pps)) {
            memcpy(client->pps, data + offset, pps_len);
            client->pps_len = pps_len;
        }

        offset += pps_len;
    }

    if (client->sps_len == 0 || client->pps_len == 0) {
        ESP_LOGW(TAG, "AVCDecoderConfigurationRecord sans SPS/PPS utilisables");
        return ESP_ERR_NOT_FOUND;
    }

        ESP_LOGW(TAG,
             "Configuration AVC : NAL-length=%u SPS=%u PPS=%u",
             client->nalu_length_size,
             (unsigned)client->sps_len,
             (unsigned)client->pps_len);

    return ESP_OK;
}

static uint32_t read_nalu_length(const uint8_t *data, uint8_t field_size)
{
    uint32_t value = 0;
    for (uint8_t i = 0; i < field_size; ++i) {
        value = (value << 8) | data[i];
    }
    return value;
}

static esp_err_t forward_avcc_access_unit(rtmp_client_t *client,
                                           const uint8_t *data,
                                           size_t length)
{
    if (client->nalu_length_size < 1 || client->nalu_length_size > 4) {
        ESP_LOGW(TAG, "Taille de préfixe NAL inconnue : %u",
                 client->nalu_length_size);
        return ESP_ERR_INVALID_STATE;
    }

    size_t offset = 0;
    size_t nalu_count = 0;
    bool contains_idr = false;

    while (offset + client->nalu_length_size <= length) {
        uint32_t nalu_len = read_nalu_length(data + offset,
                                             client->nalu_length_size);
        offset += client->nalu_length_size;

        if (nalu_len == 0 || offset + nalu_len > length) {
            return ESP_ERR_INVALID_SIZE;
        }

        uint8_t nal_type = data[offset] & 0x1FU;
        if (nal_type == 5) {
            contains_idr = true;
        }

        nalu_count++;
        offset += nalu_len;
    }

    if (offset != length || nalu_count == 0) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t required = length + nalu_count * 4U;
    if (contains_idr && client->sps_len > 0 && client->pps_len > 0) {
        required += 8U + client->sps_len + client->pps_len;
    }

    if (!ensure_annexb_capacity(client, required)) {
        return ESP_ERR_NO_MEM;
    }

    static const uint8_t start_code[4] = {0x00, 0x00, 0x00, 0x01};
    size_t output = 0;

    if (contains_idr && client->sps_len > 0 && client->pps_len > 0) {
        memcpy(client->annexb_buffer + output, start_code, sizeof(start_code));
        output += sizeof(start_code);
        memcpy(client->annexb_buffer + output, client->sps, client->sps_len);
        output += client->sps_len;

        memcpy(client->annexb_buffer + output, start_code, sizeof(start_code));
        output += sizeof(start_code);
        memcpy(client->annexb_buffer + output, client->pps, client->pps_len);
        output += client->pps_len;
    }

    offset = 0;
    while (offset + client->nalu_length_size <= length) {
        uint32_t nalu_len = read_nalu_length(data + offset,
                                             client->nalu_length_size);
        offset += client->nalu_length_size;

        memcpy(client->annexb_buffer + output, start_code, sizeof(start_code));
        output += sizeof(start_code);
        memcpy(client->annexb_buffer + output, data + offset, nalu_len);
        output += nalu_len;
        offset += nalu_len;
    }

    client->access_unit_count++;

    rtsp_bridge_send_h264_au(
        client->annexb_buffer,
        output
    );

    if (client->access_unit_count <= 20 ||
        (client->access_unit_count % 100U) == 0U) {
        ESP_LOGW(TAG,
                 "H264 AU #%lu : %u octets NAL=%u IDR=%d clients=%d",
                 (unsigned long)client->access_unit_count,
                 (unsigned)output,
                 (unsigned)nalu_count,
                 contains_idr ? 1 : 0,
                 rtsp_bridge_has_clients() ? 1 : 0);
    }

    return ESP_OK;
}

static void handle_video_message(rtmp_client_t *client,
                                 const uint8_t *payload,
                                 size_t length,
                                 uint32_t timestamp)
{
    (void)timestamp;

    if (payload == NULL || length < 5) {
        return;
    }

    uint8_t codec_id = payload[0] & 0x0FU;
    if (codec_id != 7U) {
        return;
    }

    uint8_t avc_packet_type = payload[1];
    const uint8_t *avc_payload = payload + 5;
    size_t avc_length = length - 5;

    client->video_message_count++;

    if (avc_packet_type == 0U) {
        esp_err_t result = parse_avc_sequence_header(client,
                                                      avc_payload,
                                                      avc_length);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "Séquence AVC invalide : %s",
                     esp_err_to_name(result));
        }
        return;
    }

    if (avc_packet_type == 1U) {
        esp_err_t result = forward_avcc_access_unit(client,
                                                    avc_payload,
                                                    avc_length);
        if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Access unit AVC ignorée : %s",
                     esp_err_to_name(result));
        }
    }
}

static void handle_amf_command(rtmp_client_t *client,
                               const uint8_t *payload,
                               size_t length,
                               uint32_t message_stream_id,
                               bool amf3)
{
    size_t offset = 0;

    if (amf3) {
        if (length == 0 || payload[0] != 0x00) {
            return;
        }
        offset = 1;
    }

    char command[64];
    double transaction_id = 0.0;

    if (!amf0_read_string(payload, length, &offset, command, sizeof(command))) {
        return;
    }

    if (!amf0_read_number(payload, length, &offset, &transaction_id)) {
        transaction_id = 0.0;
    }

    ESP_LOGW(TAG,
             "Commande RTMP : %s txn=%.0f stream=%lu",
             command,
             transaction_id,
             (unsigned long)message_stream_id);

    if (strcmp(command, "connect") == 0) {
        client->acknowledgement_window = RTMP_ACK_WINDOW;

        if (!send_window_ack_size(client, RTMP_ACK_WINDOW) ||
            !send_peer_bandwidth(client, RTMP_ACK_WINDOW, 2) ||
            !send_set_chunk_size(client, RTMP_OUTPUT_CHUNK_SIZE) ||
            !send_connect_result(client, transaction_id)) {
            ESP_LOGW(TAG, "Réponse connect RTMP incomplète");
        }
        return;
    }

    if (strcmp(command, "releaseStream") == 0 ||
        strcmp(command, "FCPublish") == 0 ||
        strcmp(command, "FCUnpublish") == 0 ||
        strcmp(command, "_checkbw") == 0) {
        send_simple_result(client, transaction_id, false);
        return;
    }

    if (strcmp(command, "createStream") == 0) {
        send_simple_result(client, transaction_id, true);
        return;
    }

    if (strcmp(command, "publish") == 0) {
        s_publishing = true;
        send_user_control(client, 0, message_stream_id);
        send_publish_status(client,
                            message_stream_id,
                            "NetStream.Publish.Start",
                            "Publishing started.");
        ESP_LOGW(TAG, "Publication RTMP acceptée sur le stream %lu",
                 (unsigned long)message_stream_id);
        return;
    }

    if (strcmp(command, "deleteStream") == 0 ||
        strcmp(command, "closeStream") == 0) {
        s_publishing = false;
        return;
    }

    if (strcmp(command, "getStreamLength") == 0) {
        send_simple_result(client, transaction_id, false);
    }
}

static void dispatch_message(rtmp_client_t *client,
                             uint8_t message_type,
                             uint32_t message_stream_id,
                             uint32_t timestamp,
                             const uint8_t *payload,
                             size_t payload_len)
{
    switch (message_type) {
        case RTMP_MSG_SET_CHUNK_SIZE:
            if (payload_len >= 4) {
                uint32_t new_size = read_be32(payload) & 0x7FFFFFFFU;
                if (new_size >= 1 && new_size <= 65536U) {
                    client->input_chunk_size = new_size;
                    ESP_LOGW(TAG, "Chunk RTMP entrant = %lu",
                             (unsigned long)new_size);
                }
            }
            break;

        case RTMP_MSG_ABORT:
            break;

        case RTMP_MSG_WINDOW_ACK_SIZE:
            if (payload_len >= 4) {
                client->acknowledgement_window = read_be32(payload);
            }
            break;

        case RTMP_MSG_SET_PEER_BANDWIDTH:
        case RTMP_MSG_ACK:
        case RTMP_MSG_AUDIO:
        case RTMP_MSG_AMF0_DATA:
        case RTMP_MSG_AMF3_DATA:
            break;

        case RTMP_MSG_USER_CONTROL:
            if (payload_len >= 6) {
                uint16_t event_type = read_be16(payload);
                if (event_type == 6U) {
                    uint32_t ping_value = read_be32(payload + 2);
                    send_user_control(client, 7, ping_value);
                }
            }
            break;

        case RTMP_MSG_VIDEO:
            handle_video_message(client, payload, payload_len, timestamp);
            break;

        case RTMP_MSG_AMF0_COMMAND:
            handle_amf_command(client,
                               payload,
                               payload_len,
                               message_stream_id,
                               false);
            break;

        case RTMP_MSG_AMF3_COMMAND:
            handle_amf_command(client,
                               payload,
                               payload_len,
                               message_stream_id,
                               true);
            break;

        default:
            break;
    }
}

static bool maybe_send_acknowledgement(rtmp_client_t *client)
{
    if (client->acknowledgement_window == 0) {
        return true;
    }

    uint32_t current = (uint32_t)client->bytes_received;
    uint32_t delta = current - client->last_acknowledged;

    if (delta < client->acknowledgement_window) {
        return true;
    }

    if (!send_acknowledgement(client, current)) {
        return false;
    }

    client->last_acknowledged = current;
    return true;
}

static bool read_basic_header(rtmp_client_t *client,
                              uint8_t *format,
                              uint32_t *chunk_stream_id)
{
    uint8_t first;
    if (!receive_all(client, &first, 1)) {
        return false;
    }

    *format = first >> 6;
    uint32_t csid = first & 0x3FU;

    if (csid == 0U) {
        uint8_t second;
        if (!receive_all(client, &second, 1)) {
            return false;
        }
        csid = 64U + second;
    } else if (csid == 1U) {
        uint8_t extra[2];
        if (!receive_all(client, extra, sizeof(extra))) {
            return false;
        }
        csid = 64U + extra[0] + ((uint32_t)extra[1] << 8);
    }

    if (csid >= RTMP_MAX_CHUNK_STREAMS) {
        ESP_LOGW(TAG, "Chunk stream ID trop grand : %lu",
                 (unsigned long)csid);
        return false;
    }

    *chunk_stream_id = csid;
    return true;
}

static bool read_rtmp_chunk(rtmp_client_t *client)
{
    uint8_t format;
    uint32_t chunk_stream_id;

    if (!read_basic_header(client, &format, &chunk_stream_id)) {
        return false;
    }

    rtmp_chunk_stream_t *stream = &client->streams[chunk_stream_id];
    bool continuation = stream->received > 0;

    if (continuation && format != 3U) {
        ESP_LOGW(TAG,
                 "Nouveau header sur chunk stream %lu avant fin du message",
                 (unsigned long)chunk_stream_id);
        return false;
    }

    if (!continuation) {
        uint8_t header[11];
        uint32_t timestamp_field = 0;

        if (format == 0U) {
            if (!receive_all(client, header, 11)) {
                return false;
            }

            timestamp_field = read_be24(header);
            stream->message_length = read_be24(header + 3);
            stream->message_type = header[6];
            stream->message_stream_id = read_le32(header + 7);
            stream->timestamp_delta = 0;
            stream->last_fmt = 0;
            stream->valid = true;
        } else if (format == 1U) {
            if (!stream->valid || !receive_all(client, header, 7)) {
                return false;
            }

            timestamp_field = read_be24(header);
            stream->message_length = read_be24(header + 3);
            stream->message_type = header[6];
            stream->timestamp_delta = timestamp_field;
            stream->last_fmt = 1;
        } else if (format == 2U) {
            if (!stream->valid || !receive_all(client, header, 3)) {
                return false;
            }

            timestamp_field = read_be24(header);
            stream->timestamp_delta = timestamp_field;
            stream->last_fmt = 2;
        } else {
            if (!stream->valid) {
                return false;
            }
            timestamp_field = stream->extended_timestamp
                                  ? 0xFFFFFFU
                                  : stream->timestamp_delta;
        }

        stream->extended_timestamp = timestamp_field == 0xFFFFFFU;

        if (stream->extended_timestamp) {
            uint8_t extended[4];
            if (!receive_all(client, extended, sizeof(extended))) {
                return false;
            }

            uint32_t extended_value = read_be32(extended);
            if (format == 0U) {
                stream->timestamp = extended_value;
                stream->timestamp_delta = 0;
            } else if (format == 1U || format == 2U) {
                stream->timestamp_delta = extended_value;
                stream->timestamp += extended_value;
            } else {
                if (stream->last_fmt == 0U) {
                    stream->timestamp = extended_value;
                } else {
                    stream->timestamp += extended_value;
                }
            }
        } else {
            if (format == 0U) {
                stream->timestamp = timestamp_field;
            } else if (format == 1U || format == 2U) {
                stream->timestamp += timestamp_field;
            } else {
                stream->timestamp += stream->timestamp_delta;
            }
        }

        if (stream->message_length > RTMP_MAX_MESSAGE_SIZE) {
            ESP_LOGE(TAG,
                     "Message RTMP trop grand : %lu octets",
                     (unsigned long)stream->message_length);
            return false;
        }

        if (stream->message_length > 0 &&
            !ensure_stream_capacity(stream, stream->message_length)) {
            return false;
        }

        stream->received = 0;
    } else if (stream->extended_timestamp) {
        uint8_t ignored[4];
        if (!receive_all(client, ignored, sizeof(ignored))) {
            return false;
        }
    }

    uint32_t remaining = stream->message_length - stream->received;
    uint32_t chunk_length = remaining < client->input_chunk_size
                                ? remaining
                                : client->input_chunk_size;

    if (chunk_length > 0) {
        if (!receive_all(client,
                         stream->buffer + stream->received,
                         chunk_length)) {
            return false;
        }
        stream->received += chunk_length;
    }

    if (stream->received == stream->message_length) {
        dispatch_message(client,
                         stream->message_type,
                         stream->message_stream_id,
                         stream->timestamp,
                         stream->buffer,
                         stream->message_length);
        stream->received = 0;
    }

    return maybe_send_acknowledgement(client);
}

static void configure_client_socket(int fd)
{
    struct timeval timeout = {
        .tv_sec = 15,
        .tv_usec = 0,
    };

    int keepalive = 1;
    int no_delay = 1;

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
}

static void handle_client(int fd)
{
    rtmp_client_t client;
    memset(&client, 0, sizeof(client));

    client.fd = fd;
    client.input_chunk_size = RTMP_DEFAULT_CHUNK_SIZE;
    client.output_chunk_size = RTMP_DEFAULT_CHUNK_SIZE;
    client.acknowledgement_window = RTMP_ACK_WINDOW;
    client.nalu_length_size = 4;

    configure_client_socket(fd);

    if (!perform_handshake(&client)) {
        free_client_buffers(&client);
        return;
    }

    while (s_running) {
        if (!read_rtmp_chunk(&client)) {
            break;
        }
    }

    ESP_LOGW(TAG,
             "Session RTMP terminée : vidéo=%lu AU=%lu",
             (unsigned long)client.video_message_count,
             (unsigned long)client.access_unit_count);

    free_client_buffers(&client);
}

static void server_task(void *arg)
{
    (void)arg;

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "Création socket RTMP impossible : errno=%d", errno);
        s_running = false;
        s_ready = false;
        s_server_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_listen_fd = listen_fd;

    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(s_listen_port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(listen_fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        ESP_LOGE(TAG, "Bind RTMP port %u impossible : errno=%d",
                 (unsigned)s_listen_port,
                 errno);
        close_socket_safely(&s_listen_fd);
        s_running = false;
        s_ready = false;
        s_server_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_fd, RTMP_LISTEN_BACKLOG) != 0) {
        ESP_LOGE(TAG, "Listen RTMP impossible : errno=%d", errno);
        close_socket_safely(&s_listen_fd);
        s_running = false;
        s_ready = false;
        s_server_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_ready = true;
    ESP_LOGW(TAG,
             "Serveur RTMP prêt : rtmp://192.168.4.1:%u/live/test",
             (unsigned)s_listen_port);

    while (s_running) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listen_fd, &read_set);

        struct timeval wait_time = {
            .tv_sec = 1,
            .tv_usec = 0,
        };

        int selected = select(listen_fd + 1,
                              &read_set,
                              NULL,
                              NULL,
                              &wait_time);

        if (!s_running) {
            break;
        }

        if (selected < 0) {
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGW(TAG, "select RTMP arrêté : errno=%d", errno);
            break;
        }

        if (selected == 0 || !FD_ISSET(listen_fd, &read_set)) {
            continue;
        }

        struct sockaddr_in remote;
        socklen_t remote_length = sizeof(remote);
        int client_fd = accept(listen_fd,
                               (struct sockaddr *)&remote,
                               &remote_length);

        if (client_fd < 0) {
            if (s_running) {
                ESP_LOGW(TAG, "accept RTMP impossible : errno=%d", errno);
            }
            continue;
        }

        s_client_fd = client_fd;
        s_publishing = false;

        char remote_ip[16] = {0};
        inet_ntoa_r(remote.sin_addr, remote_ip, sizeof(remote_ip));
        ESP_LOGW(TAG, "Client RTMP connecté : %s", remote_ip);

        handle_client(client_fd);

        close_socket_safely(&s_client_fd);
        s_publishing = false;
        ESP_LOGW(TAG, "Client RTMP déconnecté");
    }

    s_ready = false;
    s_publishing = false;
    close_socket_safely(&s_client_fd);
    close_socket_safely(&s_listen_fd);

    s_running = false;
    s_server_task = NULL;
    ESP_LOGW(TAG, "Serveur RTMP arrêté");
    vTaskDelete(NULL);
}

esp_err_t rtmp_ingest_start(uint16_t port)
{
    if (port == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_running || s_server_task != NULL) {
        return ESP_OK;
    }

    s_listen_port = port;
    s_ready = false;
    s_publishing = false;
    s_running = true;

    BaseType_t result = xTaskCreate(server_task,
                                    "rtmp_ingest",
                                    RTMP_SERVER_TASK_STACK,
                                    NULL,
                                    RTMP_SERVER_TASK_PRIORITY,
                                    &s_server_task);

    if (result != pdPASS) {
        s_running = false;
        s_server_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

void rtmp_ingest_stop(void)
{
    s_running = false;
    s_ready = false;
    s_publishing = false;

    close_socket_safely(&s_client_fd);
    close_socket_safely(&s_listen_fd);
}

bool rtmp_ingest_is_ready(void)
{
    return s_ready;
}

bool rtmp_ingest_is_publishing(void)
{
    return s_publishing;
}
