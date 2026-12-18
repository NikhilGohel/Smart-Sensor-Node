#include "mesh_transport.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_mesh.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <stdlib.h>
#include <string.h>

static const char *TAG = "mesh_transport";

static mesh_rx_record_cb_t s_on_record = NULL;
static mesh_rx_ack_cb_t s_on_ack = NULL;
static bool s_mesh_connected = false;
static uint32_t s_tx_count = 0;
static uint32_t s_rx_count = 0;
 static esp_netif_t *s_sta_netif = NULL;

static void parse_hex_id(const char *hex, uint8_t out[6])
{
    const size_t len = hex ? strlen(hex) : 0;
    if (len < 12) {
        ESP_LOGE(TAG, "Mesh network ID '%s' is not 12 hex characters; using 00:00:00:00:00:00",
                 hex ? hex : "(null)");
        memset(out, 0, 6);
        return;
    }
    for (size_t i = 0; i < 12; i++) {
        const char c = hex[i];
        const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                            (c >= 'A' && c <= 'F');
        if (!is_hex) {
            ESP_LOGE(TAG, "Mesh network ID contains a non-hex character '%c'; "
                     "using 00:00:00:00:00:00", c);
            memset(out, 0, 6);
            return;
        }
    }
    for (int i = 0; i < 6; i++) {
        char tmp[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
        out[i] = (uint8_t)strtoul(tmp, NULL, 16);
    }
}

/* The root obtains its address from the router over DHCP, and that arrives on
   the IP event group, not on MESH_EVENT. There is no mesh "got IP" event. */
static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
    ESP_LOGW(TAG, "Root got IP: " IPSTR "  gateway: " IPSTR,
             IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.gw));
}

static void mesh_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    (void)base;

    switch (id) {
   case MESH_EVENT_PARENT_CONNECTED: {
    s_mesh_connected = true;

    ESP_LOGI(TAG, "Mesh parent connected (layer=%d)",
             esp_mesh_get_layer());

#ifdef CONFIG_MESH_IS_ROOT
    if (s_sta_netif != NULL) {
        esp_err_t err = esp_netif_dhcpc_stop(s_sta_netif);

        if (err != ESP_OK &&
            err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
            ESP_LOGE(TAG, "DHCP stop failed: %s",
                     esp_err_to_name(err));
        }

        err = esp_netif_dhcpc_start(s_sta_netif);

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Root DHCP client started");
        } else if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGI(TAG, "Root DHCP client already started");
        } else {
            ESP_LOGE(TAG, "DHCP start failed: %s",
                     esp_err_to_name(err));
        }
    }
#endif
    break;
}

case MESH_EVENT_PARENT_DISCONNECTED:
    s_mesh_connected = false;
    ESP_LOGW(TAG, "Mesh parent disconnected");
    break;

case MESH_EVENT_ROOT_ADDRESS:
    s_mesh_connected = true;
    ESP_LOGI(TAG, "Mesh root address acquired");
    break;

#ifdef CONFIG_MESH_IS_ROOT
    if (s_sta_netif != NULL) {
        esp_err_t err = esp_netif_dhcpc_start(s_sta_netif);

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "DHCP client started for mesh root");
        } else if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGI(TAG, "DHCP client already started");
        } else {
            ESP_LOGE(TAG, "DHCP start failed: %s",
                     esp_err_to_name(err));
        }
    }
#endif
    break;
    default:
        break;
    }
}

static void mesh_rx_task(void *arg)
{
    (void)arg;
    uint8_t buf[64];
    mesh_addr_t from;
    mesh_data_t data;
    int flag = 0;

    while (1) {
        data.data = buf;
        data.size = sizeof(buf);
        esp_err_t err = esp_mesh_recv(&from, &data, pdMS_TO_TICKS(2000), &flag, NULL, 0);
        if (err == ESP_ERR_MESH_TIMEOUT) {
            continue;
        }
        if (err != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        s_rx_count++;
        if (data.size == sizeof(sensor_record_t) && s_on_record) {
            sensor_record_t rec;
            memcpy(&rec, data.data, sizeof(rec));
            if (record_verify(&rec)) {
                s_on_record(&rec, from.addr);
            } else {
                ESP_LOGW(TAG, "Dropped mesh record with invalid CRC32");
            }
        } else if (data.size == sizeof(mesh_ack_frame_t) && s_on_ack) {
            mesh_ack_frame_t ack;
            memcpy(&ack, data.data, sizeof(ack));
            if (ack.magic == MESH_ACK_MAGIC) {
                /* Only the parent may acknowledge. Without this check any mesh
                   participant could delete a record by replaying a sequence
                   number. */
                mesh_addr_t parent;
                memset(&parent, 0, sizeof(parent));
                if (esp_mesh_get_parent_bssid(&parent) == ESP_OK &&
                    memcmp(parent.addr, from.addr, 6) != 0) {
                    ESP_LOGW(TAG, "Ignored acknowledgement for seq=%lu from a non-parent node",
                             (unsigned long)ack.seq);
                } else {
                    s_on_ack(ack.seq);
                }
            }
        }
    }
}

esp_err_t mesh_transport_init(mesh_rx_record_cb_t on_record, mesh_rx_ack_cb_t on_ack)
{
    s_on_record = on_record;
    s_on_ack = on_ack;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
ESP_ERROR_CHECK(
    esp_netif_create_default_wifi_mesh_netifs(&s_sta_netif, NULL)
);

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_start());
     esp_wifi_set_max_tx_power(34);
     int8_t pwr = 0;
esp_wifi_get_max_tx_power(&pwr);
ESP_LOGW(TAG, "TX power limited to %d quarter-dBm (%d dBm)", pwr, pwr / 4);


    ESP_ERROR_CHECK(esp_mesh_init());
    ESP_ERROR_CHECK(esp_event_handler_register(MESH_EVENT, ESP_EVENT_ANY_ID,
                                               &mesh_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mesh_set_topology(MESH_TOPO_TREE));
    ESP_ERROR_CHECK(esp_mesh_set_max_layer(CONFIG_MESH_MAX_LAYER));
    ESP_ERROR_CHECK(esp_mesh_set_xon_qsize(16));

    mesh_cfg_t mcfg = MESH_INIT_CONFIG_DEFAULT();
    mcfg.channel = CONFIG_MESH_CHANNEL;
    parse_hex_id(CONFIG_MESH_NET_ID_HEX, mcfg.mesh_id.addr);

    /* The mesh config structures have fixed-size SSID and password arrays.
       Kconfig does not bound these strings, so clamp before copying. */
    size_t ssid_len = strlen(CONFIG_MESH_ROUTER_SSID);
    if (ssid_len > sizeof(mcfg.router.ssid)) {
        ESP_LOGE(TAG, "Router SSID is %u bytes; the maximum is %u. Truncating.",
                 (unsigned)ssid_len, (unsigned)sizeof(mcfg.router.ssid));
        ssid_len = sizeof(mcfg.router.ssid);
    }
    mcfg.router.ssid_len = (uint8_t)ssid_len;
    memcpy(mcfg.router.ssid, CONFIG_MESH_ROUTER_SSID, ssid_len);

    size_t pwd_len = strlen(CONFIG_MESH_ROUTER_PASSWD);
    if (pwd_len > sizeof(mcfg.router.password)) {
        ESP_LOGE(TAG, "Router password is %u bytes; the maximum is %u. Truncating.",
                 (unsigned)pwd_len, (unsigned)sizeof(mcfg.router.password));
        pwd_len = sizeof(mcfg.router.password);
    }
    memcpy(mcfg.router.password, CONFIG_MESH_ROUTER_PASSWD, pwd_len);

    mcfg.mesh_ap.max_connection = 6;
    size_t ap_pwd_len = strlen(CONFIG_MESH_AP_PASSWD);
    if (ap_pwd_len > sizeof(mcfg.mesh_ap.password)) {
        ESP_LOGE(TAG, "Mesh AP password is %u bytes; the maximum is %u. Truncating.",
                 (unsigned)ap_pwd_len, (unsigned)sizeof(mcfg.mesh_ap.password));
        ap_pwd_len = sizeof(mcfg.mesh_ap.password);
    }
    memcpy(mcfg.mesh_ap.password, CONFIG_MESH_AP_PASSWD, ap_pwd_len);

    ESP_ERROR_CHECK(esp_mesh_set_config(&mcfg));

#ifdef CONFIG_MESH_IS_ROOT
    ESP_ERROR_CHECK(esp_mesh_set_type(MESH_ROOT));
#else
    ESP_ERROR_CHECK(esp_mesh_set_type(MESH_NODE));
#endif

    ESP_ERROR_CHECK(esp_mesh_start());
    if (xTaskCreate(mesh_rx_task, "mesh_rx", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create the mesh receive task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mesh_transport_send_up(const sensor_record_t *rec)
{
    if (!rec) {
        return ESP_ERR_INVALID_ARG;
    }
    mesh_data_t data = {
        .data = (uint8_t *)rec,
        .size = sizeof(*rec),
        .proto = MESH_PROTO_BIN,
        .tos = MESH_TOS_P2P,
    };
    /* Child sends upward with NULL destination so mesh routes to root */
    esp_err_t err = esp_mesh_send(NULL, &data, MESH_DATA_P2P, NULL, 0);
    if (err == ESP_OK) {
        s_tx_count++;
    }
    return err;
}

esp_err_t mesh_transport_send_ack_down(const uint8_t dst_mac[6], uint32_t seq)
{
    mesh_ack_frame_t ack = {
        .magic = MESH_ACK_MAGIC,
        .seq = seq,
    };
    mesh_addr_t to;
    memcpy(to.addr, dst_mac, 6);
    mesh_data_t data = {
        .data = (uint8_t *)&ack,
        .size = sizeof(ack),
        .proto = MESH_PROTO_BIN,
        .tos = MESH_TOS_P2P,
    };
    esp_err_t err = esp_mesh_send(&to, &data, MESH_DATA_P2P, NULL, 0);
    if (err == ESP_OK) {
        s_tx_count++;
    }
    return err;
}

bool mesh_transport_is_connected(void)
{
    return s_mesh_connected;
}

void mesh_transport_get_stats(uint32_t *tx_count, uint32_t *rx_count)
{
    if (tx_count) *tx_count = s_tx_count;
    if (rx_count) *rx_count = s_rx_count;
}
