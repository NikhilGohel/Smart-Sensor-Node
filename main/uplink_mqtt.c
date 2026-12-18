#include "uplink_mqtt.h"
#include "esp_log.h"
#include "esp_timer.h"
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

/* Topic is drugnode/<site>/<node>/ack — the node segment identifies which
   child the verdict belongs to. */
static int parse_node_from_topic(const char *topic, int len)
{
    if (!topic || len <= 0) {
        return -1;
    }
    char buf[128];
    int n = (len < (int)sizeof(buf) - 1) ? len : (int)sizeof(buf) - 1;
    memcpy(buf, topic, (size_t)n);
    buf[n] = '\0';

    const char *p = strchr(buf, '/');          /* after "drugnode" */
    if (!p) return -1;
    p = strchr(p + 1, '/');                    /* after "<site>"   */
    if (!p) return -1;
    p++;
    if (*p < '0' || *p > '9') return -1;
    return (int)strtol(p, NULL, 10);
}

static void parse_ack_json(const char *topic, int topic_len,
                           const char *payload, int len)
{
    if (!payload || len <= 0 || !s_ack_cb) {
        return;
    }
    const int node = parse_node_from_topic(topic, topic_len);
    if (node < 0) {
        ESP_LOGW(TAG, "Ack on an unrecognised topic; ignored");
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

    /* The verdict must be the value of "result", not the word "stored"
       appearing anywhere in the buffer. */
    bool stored = false;
    const char *res = strstr(buf, "\"result\"");
    if (res) {
        const char *rc = strchr(res, ':');
        if (rc) {
            rc++;
            while (*rc == ' ' || *rc == '\t') rc++;
            if (*rc == '"') {
                rc++;
                if (strncmp(rc, "stored", 6) == 0) {
                    stored = true;
                } else if (strncmp(rc, "rejected", 8) == 0) {
                    stored = false;
                } else {
                    ESP_LOGW(TAG, "Unrecognised ack verdict; treating as rejected");
                    return;
                }
            } else {
                return;
            }
        }
    } else {
        return;
    }
    s_ack_cb(node, seq, stored);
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
        parse_ack_json(ev->topic, ev->topic_len, ev->data, ev->data_len);
        break;
    default:
        break;
    }
}

esp_err_t uplink_mqtt_init(uplink_ack_cb_t on_ack)
{
    /* The topic is drugnode/<site>/<node>/<suffix>, and the server splits on
       '/'. A site id containing '/', '+' or '#' would change the topic depth or
       turn it into a wildcard. */
    for (const char *p = CONFIG_DRUGNODE_SITE_ID; *p; p++) {
        const bool ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_';
        if (!ok) {
            ESP_LOGE(TAG, "Site id '%s' contains '%c'; only letters, digits, '-' and '_' are allowed",
                     CONFIG_DRUGNODE_SITE_ID, *p);
            return ESP_ERR_INVALID_ARG;
        }
    }
    s_ack_cb = on_ack;

    static char lwt_topic[64];
    static char lwt_msg[96];
    snprintf(lwt_topic, sizeof(lwt_topic), "drugnode/%s/%d/status",
             CONFIG_DRUGNODE_SITE_ID, CONFIG_DRUGNODE_NODE_ADDR);
    snprintf(lwt_msg, sizeof(lwt_msg),
             "{\"state\":\"offline\",\"node\":%d}", CONFIG_DRUGNODE_NODE_ADDR);

    /* A private CA cannot be validated by the public root bundle, so an
       explicitly configured CA takes precedence over it. */
    const bool have_ca = (CONFIG_MQTT_CA_PEM[0] != '\0');

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_MQTT_BROKER_URI,
        .broker.verification.crt_bundle_attach = have_ca ? NULL : esp_crt_bundle_attach,
        .broker.verification.certificate = have_ca ? CONFIG_MQTT_CA_PEM : NULL,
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

    /* "fl" carries the validity bitmask: bit0 temperature, bit1 humidity,
       bit2 differential pressure. A field whose bit is clear was not measured
       and must be treated as unknown, not as zero. */
    const int n = snprintf(json, sizeof(json),
             "{\"node\":%u,\"seq\":%lu,\"fl\":%u,\"t\":%.2f,\"rh\":%.1f,\"dp\":%d,"
             "\"up\":%lu,\"now\":%lu,\"profile\":\"%s\"}",
             (unsigned)rec->node,
             (unsigned long)rec->seq,
             (unsigned)rec->flags,
             (double)rec->t_c100 / 100.0,
             (double)rec->rh100 / 100.0,
             (int)rec->dp_pa,
             (unsigned long)rec->uptime_ms,
             /* "now" is the node's uptime at the moment of publication. The
                server subtracts (now - up) from the arrival time to recover the
                instant the measurement was actually taken. */
             (unsigned long)(esp_timer_get_time() / 1000LL),
             CONFIG_DRUGNODE_PROFILE);
    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "Telemetry payload truncated (%d of %u); not published",
                 n, (unsigned)sizeof(json));
        return ESP_FAIL;
    }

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

    const int n = snprintf(json, sizeof(json),
             "{\"state\":\"online\",\"node\":%d,\"polls_ok\":%lu,\"polls_fail\":%lu,"
             "\"queued\":%lu,\"dropped\":%lu,\"mesh_tx\":%lu,\"mesh_rx\":%lu}",
             CONFIG_DRUGNODE_NODE_ADDR,
             (unsigned long)polls_ok,
             (unsigned long)polls_fail,
             (unsigned long)queued,
             (unsigned long)dropped,
             (unsigned long)mesh_tx,
             (unsigned long)mesh_rx);
    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "Status payload truncated; not published");
        return ESP_FAIL;
    }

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
