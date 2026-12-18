#include "store.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "store";

#define RING_MAGIC          0x44525547UL /* "DRUG" */
#define RING_FILE_PATH      "/spiffs/ring.bin"
#define QUARANTINE_PATH     "/spiffs/quarantine.bin"
#define NVS_NAMESPACE       "drugstore"

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} ring_header_t;

_Static_assert(sizeof(ring_header_t) == 16, "ring_header_t must be 16 bytes");

static SemaphoreHandle_t s_mutex = NULL;
static FILE *s_ring_fp = NULL;
static nvs_handle_t s_nvs = 0;

static uint32_t s_head = 0;
static uint32_t s_tail = 0;
static uint32_t s_count = 0;
static uint32_t s_next_seq = 1;
static uint32_t s_dropped = 0;

static bool     s_reserved_valid = false;
static uint32_t s_reserved_seq = 0;
static uint32_t s_reserved_ms = 0;   /* when it was taken, for the retry timeout */

static long slot_offset(uint32_t idx)
{
    return (long)sizeof(ring_header_t) + (long)idx * (long)sizeof(sensor_record_t);
}

static esp_err_t persist_nvs_state(void)
{
    esp_err_t err = ESP_OK;
    err |= nvs_set_u32(s_nvs, "head", s_head);
    err |= nvs_set_u32(s_nvs, "tail", s_tail);
    err |= nvs_set_u32(s_nvs, "count", s_count);
    err |= nvs_set_u32(s_nvs, "seq", s_next_seq);
    err |= nvs_set_u32(s_nvs, "dropped", s_dropped);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    return err;
}

static esp_err_t write_ring_header(void)
{
    ring_header_t hdr = {
        .magic = RING_MAGIC,
        .head = s_head,
        .tail = s_tail,
        .count = s_count,
    };
    if (fseek(s_ring_fp, 0, SEEK_SET) != 0) {
        return ESP_FAIL;
    }
    if (fwrite(&hdr, sizeof(hdr), 1, s_ring_fp) != 1) {
        return ESP_FAIL;
    }
    fflush(s_ring_fp);
    return ESP_OK;
}

esp_err_t store_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    esp_vfs_spiffs_conf_t spiffs_conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&spiffs_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        return err;
    }

    s_ring_fp = fopen(RING_FILE_PATH, "r+b");
    if (!s_ring_fp) {
        s_ring_fp = fopen(RING_FILE_PATH, "w+b");
        if (!s_ring_fp) {
            return ESP_FAIL;
        }
        s_head = 0;
        s_tail = 0;
        s_count = 0;
        write_ring_header();
        persist_nvs_state();
        ESP_LOGI(TAG, "Created new ring buffer (%d slots)", CONFIG_STORE_CAPACITY);
    } else {
        /* Recover queue state from NVS metadata. The on-flash header is read as
           an independent cross-check: it is written after the record and before
           the NVS commit, so a disagreement means a write was interrupted. */
        ring_header_t hdr;
        bool hdr_ok = false;
        if (fseek(s_ring_fp, 0, SEEK_SET) == 0 &&
            fread(&hdr, sizeof(hdr), 1, s_ring_fp) == 1) {
            hdr_ok = (hdr.magic == RING_MAGIC &&
                      hdr.head  < CONFIG_STORE_CAPACITY &&
                      hdr.tail  < CONFIG_STORE_CAPACITY &&
                      hdr.count <= CONFIG_STORE_CAPACITY);
        }

        nvs_get_u32(s_nvs, "head", &s_head);
        nvs_get_u32(s_nvs, "tail", &s_tail);
        nvs_get_u32(s_nvs, "count", &s_count);
        nvs_get_u32(s_nvs, "seq", &s_next_seq);
        nvs_get_u32(s_nvs, "dropped", &s_dropped);

        if (s_head >= CONFIG_STORE_CAPACITY || s_tail >= CONFIG_STORE_CAPACITY ||
            s_count > CONFIG_STORE_CAPACITY) {
            ESP_LOGW(TAG, "Corrupt NVS queue metadata; resetting queue");
            s_head = 0;
            s_tail = 0;
            s_count = 0;
            write_ring_header();
            persist_nvs_state();
        }
        if (!hdr_ok) {
            ESP_LOGW(TAG, "Ring header missing or invalid; rebuilding it from NVS");
            write_ring_header();
        } else if (hdr.count != s_count || hdr.head != s_head || hdr.tail != s_tail) {
            /* NVS is authoritative: it is committed last. A mismatch means the
               previous shutdown interrupted a write. Keep NVS and rewrite the
               header so the two agree again. */
            ESP_LOGW(TAG, "Ring header (h=%lu t=%lu c=%lu) disagrees with NVS "
                     "(h=%lu t=%lu c=%lu); trusting NVS",
                     (unsigned long)hdr.head, (unsigned long)hdr.tail,
                     (unsigned long)hdr.count,
                     (unsigned long)s_head, (unsigned long)s_tail,
                     (unsigned long)s_count);
            write_ring_header();
        }

        ESP_LOGI(TAG, "Recovered store: count=%lu, next_seq=%lu, dropped=%lu",
                 (unsigned long)s_count, (unsigned long)s_next_seq, (unsigned long)s_dropped);
    }

    return ESP_OK;
}

esp_err_t store_next_seq(uint32_t *out_seq)
{
    if (!out_seq) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    const uint32_t seq = s_next_seq;
    esp_err_t err = nvs_set_u32(s_nvs, "seq", s_next_seq + 1U);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        /* Refuse to hand out a number that was not persisted: after a reboot the
           same number would be issued again and the server would discard the
           new record as a duplicate. */
        ESP_LOGE(TAG, "Cannot persist the sequence counter (%s); record not created",
                 esp_err_to_name(err));
        xSemaphoreGive(s_mutex);
        return err;
    }
    s_next_seq = seq + 1U;
    *out_seq = seq;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t store_append(const sensor_record_t *rec)
{
    if (!rec) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (s_count >= CONFIG_STORE_CAPACITY) {
        /* Never overwrite a record currently reserved in flight */
        if (s_reserved_valid) {
            s_dropped++;
            persist_nvs_state();
            xSemaphoreGive(s_mutex);
            ESP_LOGW(TAG, "Ring full and head reserved (seq=%lu); append refused",
                     (unsigned long)s_reserved_seq);
            return ESP_ERR_NO_MEM;
        }
        /* Sacrifice oldest unsent record and count the drop */
        s_head = (s_head + 1U) % CONFIG_STORE_CAPACITY;
        s_count--;
        s_dropped++;
    }

    /* Rule: Write the record BEFORE moving any index */
    if (fseek(s_ring_fp, slot_offset(s_tail), SEEK_SET) != 0 ||
        fwrite(rec, sizeof(*rec), 1, s_ring_fp) != 1) {
        xSemaphoreGive(s_mutex);
        return ESP_FAIL;
    }
    if (fflush(s_ring_fp) != 0) {
        /* The record reached the file but not the storage medium. It is not
           counted, so it is ignored rather than half-written. */
        ESP_LOGE(TAG, "fflush failed; record not committed to the queue");
        xSemaphoreGive(s_mutex);
        return ESP_FAIL;
    }

    s_tail = (s_tail + 1U) % CONFIG_STORE_CAPACITY;
    s_count++;

    if (write_ring_header() != ESP_OK) {
        ESP_LOGE(TAG, "Ring header write failed; header may be stale");
    }
    const esp_err_t perr = persist_nvs_state();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "NVS commit failed (%s); queue state is volatile",
                 esp_err_to_name(perr));
        xSemaphoreGive(s_mutex);
        return perr;
    }

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t store_peek_and_reserve(sensor_record_t *out_rec)
{
    if (!out_rec) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    /* Only one record may be in flight at a time. Without this guard the flush
       loop re-reads the same head slot every cycle and retransmits it until the
       acknowledgement arrives, flooding the mesh with duplicates. */
    if (s_reserved_valid) {
        const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000LL);
        if ((uint32_t)(now - s_reserved_ms) < (uint32_t)CONFIG_STORE_ACK_TIMEOUT_MS) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGW(TAG, "No acknowledgement for seq=%lu within %d ms; retrying it",
                 (unsigned long)s_reserved_seq, CONFIG_STORE_ACK_TIMEOUT_MS);
        s_reserved_valid = false;
        s_reserved_seq = 0;
    }

    while (s_count > 0) {
        sensor_record_t rec;
        if (fseek(s_ring_fp, slot_offset(s_head), SEEK_SET) != 0 ||
            fread(&rec, sizeof(rec), 1, s_ring_fp) != 1) {
            xSemaphoreGive(s_mutex);
            return ESP_FAIL;
        }

        if (!record_verify(&rec)) {
            ESP_LOGE(TAG, "CRC32 mismatch at head slot %lu; retiring corrupt slot",
                     (unsigned long)s_head);
            s_head = (s_head + 1U) % CONFIG_STORE_CAPACITY;
            s_count--;
            s_dropped++;
            write_ring_header();
            persist_nvs_state();
            continue;
        }

        s_reserved_valid = true;
        s_reserved_seq = rec.seq;
        s_reserved_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        *out_rec = rec;
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }

    xSemaphoreGive(s_mutex);
    return ESP_ERR_NOT_FOUND;
}

void store_release_reservation(uint32_t seq)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_reserved_valid && s_reserved_seq == seq) {
        s_reserved_valid = false;
        s_reserved_seq = 0;
        s_reserved_ms = 0;
    }
    xSemaphoreGive(s_mutex);
}

esp_err_t store_pop_if_match(uint32_t expected_seq, bool quarantine)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (s_count == 0) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    sensor_record_t head_rec;
    if (fseek(s_ring_fp, slot_offset(s_head), SEEK_SET) != 0 ||
        fread(&head_rec, sizeof(head_rec), 1, s_ring_fp) != 1) {
        xSemaphoreGive(s_mutex);
        return ESP_FAIL;
    }

    if (head_rec.seq != expected_seq) {
        xSemaphoreGive(s_mutex);
        ESP_LOGW(TAG, "Pop seq mismatch: head=%lu, expected=%lu",
                 (unsigned long)head_rec.seq, (unsigned long)expected_seq);
        return ESP_ERR_INVALID_STATE;
    }

    if (quarantine) {
        FILE *qfp = fopen(QUARANTINE_PATH, "ab");
        bool kept = false;
        if (qfp) {
            kept = (fwrite(&head_rec, sizeof(head_rec), 1, qfp) == 1);
            if (fclose(qfp) != 0) {
                kept = false;
            }
        }
        if (!kept) {
            /* Do not remove the only copy of a rejected record just because the
               quarantine file could not be written. */
            ESP_LOGE(TAG, "Quarantine write failed for seq=%lu; record retained",
                     (unsigned long)expected_seq);
            xSemaphoreGive(s_mutex);
            return ESP_FAIL;
        }
        ESP_LOGW(TAG, "Quarantined rejected record seq=%lu", (unsigned long)expected_seq);
    }

    s_head = (s_head + 1U) % CONFIG_STORE_CAPACITY;
    s_count--;
    if (s_reserved_valid && s_reserved_seq == expected_seq) {
        s_reserved_valid = false;
        s_reserved_seq = 0;
        s_reserved_ms = 0;
    }
    write_ring_header();
    persist_nvs_state();

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

uint32_t store_get_count(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t c = s_count;
    xSemaphoreGive(s_mutex);
    return c;
}

uint32_t store_get_dropped(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t d = s_dropped;
    xSemaphoreGive(s_mutex);
    return d;
}
