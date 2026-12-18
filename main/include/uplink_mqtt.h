#ifndef UPLINK_MQTT_H
#define UPLINK_MQTT_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "record.h"

/* The node is carried through from the ack topic. Sequence numbers are
   per-node, so (node, seq) is the identity — seq alone collides between
   children and would acknowledge the wrong record. */
typedef void (*uplink_ack_cb_t)(int node, uint32_t seq, bool stored);

esp_err_t uplink_mqtt_init(uplink_ack_cb_t on_ack);
esp_err_t uplink_mqtt_publish_record(const sensor_record_t *rec);
esp_err_t uplink_mqtt_publish_status(uint32_t polls_ok, uint32_t polls_fail,
                                     uint32_t queued, uint32_t dropped,
                                     uint32_t mesh_tx, uint32_t mesh_rx);
bool      uplink_mqtt_is_connected(void);

#endif /* UPLINK_MQTT_H */
