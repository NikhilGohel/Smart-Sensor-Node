#include "uplink_mqtt.h"
#include "esp_log.h"
#include "sdkconfig.h"

#ifdef CONFIG_MESH_IS_ROOT

#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "uplink_mqtt";

static esp_mqtt_client_handle_t s_client = NULL;
static uplink_ack_cb_t s_ack_cb = NULL;
static bool s_connected = false;

static void parse_ack_json(const char *payload, int len)
{
    if (!payload || len <= 0 || !s_ack_cb) {
        return;
    }
    char buf[160];
    int copy_len = (len < (int)sizeof(buf) - 1) ? len : (int)sizeof(buf) - 1;
    memcpy(buf, payload, (size_t)copy_len);
    buf[copy_len] = '\0';

    const char *seq_pos = strstr(buf, "\"seq\"");
    if (!seq_pos) {
        return;
    }
    const char *colon = strchr(seq_pos, ':');
    if (!colon) {
        return;
    }
    uint32_t seq = (uint32_t)strtoul(colon + 1, NULL, 10);
    bool stored = (strstr(buf, "\"stored\"") != NULL);
    s_ack_cb(seq, stored);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "MQTT TLS connected");
        esp_mqtt_client_subscribe(s_client, "drugnode/+/+/ack", 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "MQTT TLS disconnected");
        break;
    case MQTT_EVENT_DATA:
        parse_ack_json(ev->data, ev->data_len);
        break;
    default:
        break;
    }
}

esp_err_t uplink_mqtt_init(uplink_ack_cb_t on_ack)
{
    s_ack_cb = on_ack;

    static char lwt_topic[64];
    static char lwt_msg[96];
    snprintf(lwt_topic, sizeof(lwt_topic), "drugnode/%s/%d/status",
             CONFIG_DRUGNODE_SITE_ID, CONFIG_DRUGNODE_NODE_ADDR);
    snprintf(lwt_msg, sizeof(lwt_msg),
             "{\"state\":\"offline\",\"node\":%d}", CONFIG_DRUGNODE_NODE_ADDR);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_MQTT_BROKER_URI,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.username = CONFIG_MQTT_USERNAME,
        .credentials.authentication.password = CONFIG_MQTT_PASSWORD,
        .session.last_will = {
            .topic = lwt_topic,
            .msg = lwt_msg,
            .msg_len = (int)strlen(lwt_msg),
            .qos = 1,
            .retain = 1,
        },
    };

    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        return ESP_FAIL;
    }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    return esp_mqtt_client_start(s_client);
}

esp_err_t uplink_mqtt_publish_record(const sensor_record_t *rec)
{
    if (!s_client || !s_connected || !rec) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[64];
    char json[192];
    snprintf(topic, sizeof(topic), "drugnode/%s/%u/telemetry",
             CONFIG_DRUGNODE_SITE_ID, (unsigned)rec->node);

    snprintf(json, sizeof(json),
             "{\"node\":%u,\"seq\":%lu,\"t\":%.2f,\"rh\":%.1f,\"dp\":%d,\"up\":%lu}",
             (unsigned)rec->node,
             (unsigned long)rec->seq,
             (double)rec->t_c100 / 100.0,
             (double)rec->rh100 / 100.0,
             (int)rec->dp_pa,
             (unsigned long)rec->uptime_ms);

    int msg_id = esp_mqtt_client_publish(s_client, topic, json, 0, 1, 0);
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t uplink_mqtt_publish_status(uint32_t polls_ok, uint32_t polls_fail,
                                     uint32_t queued, uint32_t dropped,
                                     uint32_t mesh_tx, uint32_t mesh_rx)
{
    if (!s_client || !s_connected) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[64];
    char json[224];
    snprintf(topic, sizeof(topic), "drugnode/%s/%d/status",
             CONFIG_DRUGNODE_SITE_ID, CONFIG_DRUGNODE_NODE_ADDR);

    snprintf(json, sizeof(json),
             "{\"state\":\"online\",\"node\":%d,\"polls_ok\":%lu,\"polls_fail\":%lu,"
             "\"queued\":%lu,\"dropped\":%lu,\"mesh_tx\":%lu,\"mesh_rx\":%lu}",
             CONFIG_DRUGNODE_NODE_ADDR,
             (unsigned long)polls_ok,
             (unsigned long)polls_fail,
             (unsigned long)queued,
             (unsigned long)dropped,
             (unsigned long)mesh_tx,
             (unsigned long)mesh_rx);

    int msg_id = esp_mqtt_client_publish(s_client, topic, json, 0, 1, 1);
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}

bool uplink_mqtt_is_connected(void)
{
    return s_connected;
}

#else /* !CONFIG_MESH_IS_ROOT */

esp_err_t uplink_mqtt_init(uplink_ack_cb_t on_ack)
{
    (void)on_ack;
    return ESP_OK;
}

esp_err_t uplink_mqtt_publish_record(const sensor_record_t *rec)
{
    (void)rec;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t uplink_mqtt_publish_status(uint32_t polls_ok, uint32_t polls_fail,
                                     uint32_t queued, uint32_t dropped,
                                     uint32_t mesh_tx, uint32_t mesh_rx)
{
    (void)polls_ok; (void)polls_fail; (void)queued;
    (void)dropped; (void)mesh_tx; (void)mesh_rx;
    return ESP_ERR_NOT_SUPPORTED;
}

bool uplink_mqtt_is_connected(void)
{
    return false;
}

#endif /* CONFIG_MESH_IS_ROOT */
