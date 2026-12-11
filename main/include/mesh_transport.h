#ifndef MESH_TRANSPORT_H
#define MESH_TRANSPORT_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "record.h"

#define MESH_ACK_MAGIC 0xA5U

typedef struct __attribute__((packed)) {
    uint8_t  magic; /* MESH_ACK_MAGIC (0xA5) */
    uint32_t seq;   /* Little-endian sequence number */
} mesh_ack_frame_t;

_Static_assert(sizeof(mesh_ack_frame_t) == 5, "mesh_ack_frame_t must be 5 bytes");

typedef void (*mesh_rx_record_cb_t)(const sensor_record_t *rec, const uint8_t src_mac[6]);
typedef void (*mesh_rx_ack_cb_t)(uint32_t seq);

esp_err_t mesh_transport_init(mesh_rx_record_cb_t on_record, mesh_rx_ack_cb_t on_ack);
esp_err_t mesh_transport_send_up(const sensor_record_t *rec);
esp_err_t mesh_transport_send_ack_down(const uint8_t dst_mac[6], uint32_t seq);
bool      mesh_transport_is_connected(void);
void      mesh_transport_get_stats(uint32_t *tx_count, uint32_t *rx_count);

#endif /* MESH_TRANSPORT_H */
