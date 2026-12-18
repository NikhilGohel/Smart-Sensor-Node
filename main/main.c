#include "board_config.h"
#include "record.h"
#include "modbus_rtu.h"
#include "store.h"
#include "mesh_transport.h"
#include "uplink_mqtt.h"

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <string.h>

static const char *TAG = "main";

#define PENDING_TABLE_SIZE 16

#ifdef CONFIG_MESH_IS_ROOT
/* The pending table exists only on the root: it maps a sequence number back to
   the child that still holds that record, so the server's acknowledgement can
   be routed to it. A child never needs it, and compiling it there produces an
   unused-function warning. */
typedef struct {
    bool     used;
    int      node;      /* sequence numbers are per-node, so the key is (node, seq) */
    uint32_t seq;
    uint8_t  src_mac[6];
} pending_entry_t;

static pending_entry_t s_pending[PENDING_TABLE_SIZE];
static SemaphoreHandle_t s_pending_mutex = NULL;

static bool pending_put(int node, uint32_t seq, const uint8_t src_mac[6])
{
    xSemaphoreTake(s_pending_mutex, portMAX_DELAY);
    for (int i = 0; i < PENDING_TABLE_SIZE; i++) {
        if (!s_pending[i].used ||
            (s_pending[i].node == node && s_pending[i].seq == seq)) {
            s_pending[i].used = true;
            s_pending[i].node = node;
            s_pending[i].seq = seq;
            memcpy(s_pending[i].src_mac, src_mac, 6);
            xSemaphoreGive(s_pending_mutex);
            return true;
        }
    }
    xSemaphoreGive(s_pending_mutex);
    ESP_LOGW(TAG, "Pending table full; seq=%lu will not be acked", (unsigned long)seq);
    return false;
}

static bool pending_take(int node, uint32_t seq, uint8_t out_mac[6])
{
    xSemaphoreTake(s_pending_mutex, portMAX_DELAY);
    for (int i = 0; i < PENDING_TABLE_SIZE; i++) {
        if (s_pending[i].used && s_pending[i].node == node && s_pending[i].seq == seq) {
            memcpy(out_mac, s_pending[i].src_mac, 6);
            s_pending[i].used = false;
            xSemaphoreGive(s_pending_mutex);
            return true;
        }
    }
    xSemaphoreGive(s_pending_mutex);
    return false;
}
#endif /* CONFIG_MESH_IS_ROOT */

static void on_modbus_sample(const modbus_reading_t *reading, void *ctx)
{
    (void)ctx;
    uint32_t seq = 0;
    if (store_next_seq(&seq) != ESP_OK) {
        ESP_LOGW(TAG, "Sample discarded: no durable sequence number available");
        return;
    }

    sensor_record_t rec = {
        .seq = seq,
        .node = (uint8_t)CONFIG_DRUGNODE_NODE_ADDR,
        .flags = reading->flags,
        .t_c100 = reading->t_c100,
        .rh100 = reading->rh100,
        .dp_pa = reading->dp_pa,
        .uptime_ms = (uint32_t)(esp_timer_get_time() / 1000LL),
    };
    record_seal(&rec);

    if (store_append(&rec) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to append record seq=%lu", (unsigned long)rec.seq);
    }
}

static void on_mesh_record_rx(const sensor_record_t *rec, const uint8_t src_mac[6])
{
#ifdef CONFIG_MESH_IS_ROOT
    /* Publish only if the acknowledgement route was registered. Publishing a
       record the root cannot route an ack for would leave the child retrying
       it forever. */
    if (!pending_put((int)rec->node, rec->seq, src_mac)) {
        ESP_LOGW(TAG, "Not publishing seq=%lu: no pending slot to route its ack",
                 (unsigned long)rec->seq);
        return;
    }
    if (uplink_mqtt_publish_record(rec) != ESP_OK) {
        ESP_LOGW(TAG, "Root MQTT publish failed for child seq=%lu", (unsigned long)rec->seq);
    }
#else
    (void)rec;
    (void)src_mac;
#endif
}

static void on_mesh_ack_rx(uint32_t seq)
{
    ESP_LOGI(TAG, "Mesh ack received for seq=%lu", (unsigned long)seq);
    store_pop_if_match(seq, false);
}

#ifdef CONFIG_MESH_IS_ROOT
/* Root only: the server confirmed a record. Route the acknowledgement back to
   the child that still holds it, or pop it locally if the root stored it. */
static void on_server_ack(int node, uint32_t seq, bool stored)
{
    if (!stored) {
        ESP_LOGW(TAG, "Server rejected node=%d seq=%lu; retaining on node",
                 node, (unsigned long)seq);
        return;
    }

    uint8_t child_mac[6];
    if (pending_take(node, seq, child_mac)) {
        mesh_transport_send_ack_down(child_mac, seq);
    } else if (node == CONFIG_DRUGNODE_NODE_ADDR) {
        /* The root's own records are published locally, so they never enter
           the pending table; pop them here instead of dropping the ack. */
        store_pop_if_match(seq, false);
    } else {
        ESP_LOGW(TAG, "Ack for node=%d seq=%lu with no pending entry; ignored",
                 node, (unsigned long)seq);
    }
}
#endif /* CONFIG_MESH_IS_ROOT */

static void tx_flush_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);

    while (1) {
        esp_task_wdt_reset();

        sensor_record_t rec;
        if (store_peek_and_reserve(&rec) == ESP_OK) {
#ifdef CONFIG_MESH_IS_ROOT
            if (uplink_mqtt_is_connected()) {
                if (uplink_mqtt_publish_record(&rec) != ESP_OK) {
                    store_release_reservation(rec.seq);
                }
            } else {
                store_release_reservation(rec.seq);
            }
#else
            if (mesh_transport_is_connected()) {
                if (mesh_transport_send_up(&rec) != ESP_OK) {
                    store_release_reservation(rec.seq);
                }
            } else {
                store_release_reservation(rec.seq);
            }
#endif
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

#ifdef CONFIG_MESH_IS_ROOT
    s_pending_mutex = xSemaphoreCreateMutex();
    if (!s_pending_mutex) {
        ESP_LOGE(TAG, "Could not create the pending-table mutex");
        return;
    }
#endif
    ESP_ERROR_CHECK(store_init());
    ESP_ERROR_CHECK(modbus_rtu_init());
    ESP_ERROR_CHECK(mesh_transport_init(on_mesh_record_rx, on_mesh_ack_rx));

#ifdef CONFIG_MESH_IS_ROOT
    ESP_ERROR_CHECK(uplink_mqtt_init(on_server_ack));
#endif

    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms = CONFIG_DRUGNODE_WDT_TIMEOUT_S * 1000U,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    esp_task_wdt_reconfigure(&wdt_cfg);
    esp_task_wdt_add(NULL);

    ESP_ERROR_CHECK(modbus_rtu_start_task(on_modbus_sample, NULL));
    if (xTaskCreate(tx_flush_task, "tx_flush", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create the transmit task; queued records will not be sent");
        return;
    }

    while (1) {
        esp_task_wdt_reset();
        uint32_t ok = 0, fail = 0, mtx = 0, mrx = 0;
        modbus_rtu_get_stats(&ok, &fail);
        mesh_transport_get_stats(&mtx, &mrx);
        uint32_t queued = store_get_count();
        uint32_t dropped = store_get_dropped();

        /* Report the address every heartbeat. A root with 0.0.0.0 has no lease,
           and no MQTT connection is possible until DHCP completes. */
        esp_netif_ip_info_t ip_info;
        memset(&ip_info, 0, sizeof(ip_info));
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif) {
            esp_netif_get_ip_info(sta_netif, &ip_info);
        }

        ESP_LOGI(TAG, "Heartbeat: ip=" IPSTR " ok=%lu fail=%lu queued=%lu dropped=%lu mtx=%lu mrx=%lu",
                 IP2STR(&ip_info.ip),
                 (unsigned long)ok, (unsigned long)fail,
                 (unsigned long)queued, (unsigned long)dropped,
                 (unsigned long)mtx, (unsigned long)mrx);

#ifdef CONFIG_MESH_IS_ROOT
        uplink_mqtt_publish_status(ok, fail, queued, dropped, mtx, mrx);
#endif
        /* Sleep in slices shorter than the watchdog timeout. Sleeping for the
           whole heartbeat interval leaves the task idle across the timeout and
           the watchdog panics the node on every cycle. */
        const uint32_t slice_ms = 1000;
        uint32_t remaining = CONFIG_MQTT_HEARTBEAT_INTERVAL_MS;
        while (remaining > 0) {
            const uint32_t step = (remaining < slice_ms) ? remaining : slice_ms;
            vTaskDelay(pdMS_TO_TICKS(step));
            esp_task_wdt_reset();
            remaining -= step;
        }
    }
}
