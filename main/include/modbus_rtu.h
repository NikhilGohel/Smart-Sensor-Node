#ifndef MODBUS_RTU_H
#define MODBUS_RTU_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum {
    MODBUS_OK = 0,
    MODBUS_ERR_TIMEOUT,
    MODBUS_ERR_CRC,
    MODBUS_ERR_EXCEPTION,
    MODBUS_ERR_FRAME,
    MODBUS_ERR_IO
} modbus_err_t;

typedef struct {
    int16_t  t_c100;
    uint16_t rh100;
    int16_t  dp_pa;
    uint8_t  flags;
} modbus_reading_t;

/* Pure protocol helpers (compiled in both ESP-IDF and host tests) */
uint16_t modbus_crc16(const uint8_t *buf, size_t len);
size_t   modbus_build_request(uint8_t slave, uint8_t func, uint16_t start_reg,
                              uint16_t count, uint8_t out_frame[8]);
modbus_err_t modbus_parse_reply(const uint8_t *frame, size_t frame_len,
                                uint8_t expected_slave, uint8_t expected_func,
                                uint16_t expected_count, uint16_t *out_regs,
                                uint8_t *out_exception_code);

#ifdef ESP_PLATFORM
#include "esp_err.h"
typedef void (*modbus_sample_cb_t)(const modbus_reading_t *reading, void *ctx);

esp_err_t modbus_rtu_init(void);
esp_err_t modbus_rtu_start_task(modbus_sample_cb_t cb, void *ctx);
void      modbus_rtu_get_stats(uint32_t *polls_ok, uint32_t *polls_fail);
#endif

#endif /* MODBUS_RTU_H */
