#ifndef STORE_H
#define STORE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "record.h"

esp_err_t store_init(void);
esp_err_t store_append(const sensor_record_t *rec);

/*
 * Atomically peeks the oldest uncorrupted record and reserves its sequence
 * number under a single mutex lock. Retires CRC-corrupted slots automatically.
 */
esp_err_t store_peek_and_reserve(sensor_record_t *out_rec);
void      store_release_reservation(uint32_t seq);

/*
 * Removes the head record ONLY if head still holds expected_seq.
 * If quarantine is true, writes the record to /spiffs/quarantine.bin first.
 */
esp_err_t store_pop_if_match(uint32_t expected_seq, bool quarantine);

/* Allocates the next sequence number and persists the counter before returning
   it. Fails rather than issuing a number that could be reused after a reboot. */
esp_err_t store_next_seq(uint32_t *out_seq);
uint32_t  store_get_count(void);
uint32_t  store_get_dropped(void);

#endif /* STORE_H */
