#ifndef RECORD_H
#define RECORD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * Layout version. The record is a fixed 20 bytes with no room for a separate
 * version field, so the top two bits of the flags byte carry it. A future
 * change to the layout MUST bump this and the reader must reject records whose
 * version it does not understand — otherwise an old record of the same size
 * would pass the CRC and be decoded under the wrong definition.
 */
#define RECORD_LAYOUT_VERSION    0u
#define RECORD_FLAG_VERSION_MASK 0xC0u
#define RECORD_FLAG_VERSION(v)   ((uint8_t)(((v) << 6) & RECORD_FLAG_VERSION_MASK))

#define RECORD_FLAG_TEMP_VALID  (1U << 0)
#define RECORD_FLAG_RH_VALID    (1U << 1)
#define RECORD_FLAG_DP_VALID    (1U << 2)

/*
 * 20-byte packed sensor record stored in SPIFFS ring buffer.
 * CRC32 covers the first 16 bytes (seq through uptime_ms).
 */
typedef struct __attribute__((packed)) {
    uint32_t seq;        /* Monotonic sequence number */
    uint8_t  node;       /* Logical node address (1..254) */
    uint8_t  flags;      /* bits 0-2 validity, bits 6-7 layout version */
    int16_t  t_c100;     /* Temperature in 0.01 deg C */
    uint16_t rh100;      /* Relative humidity in 0.01 %RH */
    int16_t  dp_pa;      /* Differential pressure in Pa */
    uint32_t uptime_ms;  /* Node uptime in milliseconds */
    uint32_t crc;        /* IEEE 802.3 CRC32 over first 16 bytes */
} sensor_record_t;

_Static_assert(sizeof(sensor_record_t) == 20, "sensor_record_t must be exactly 20 bytes");

/* Standard IEEE 802.3 CRC32 (poly 0xEDB88320) */
static inline uint32_t record_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320UL & mask);
        }
    }
    return ~crc;
}

static inline void record_seal(sensor_record_t *rec)
{
    rec->crc = record_crc32((const uint8_t *)rec, offsetof(sensor_record_t, crc));
}

static inline bool record_verify(const sensor_record_t *rec)
{
    uint32_t expected = record_crc32((const uint8_t *)rec, offsetof(sensor_record_t, crc));
    return rec->crc == expected;
}

#endif /* RECORD_H */
