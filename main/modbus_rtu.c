#include "modbus_rtu.h"
#include "record.h"
#include <string.h>

uint16_t modbus_crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)buf[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 0x0001U) {
                crc = (crc >> 1) ^ 0xA001U;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

size_t modbus_build_request(uint8_t slave, uint8_t func, uint16_t start_reg,
                            uint16_t count, uint8_t out_frame[8])
{
    out_frame[0] = slave;
    out_frame[1] = func;
    out_frame[2] = (uint8_t)((start_reg >> 8) & 0xFFU);
    out_frame[3] = (uint8_t)(start_reg & 0xFFU);
    out_frame[4] = (uint8_t)((count >> 8) & 0xFFU);
    out_frame[5] = (uint8_t)(count & 0xFFU);
    uint16_t crc = modbus_crc16(out_frame, 6);
    out_frame[6] = (uint8_t)(crc & 0xFFU);        /* CRC low byte first */
    out_frame[7] = (uint8_t)((crc >> 8) & 0xFFU); /* CRC high byte second */
    return 8;
}

modbus_err_t modbus_parse_reply(const uint8_t *frame, size_t frame_len,
                                uint8_t expected_slave, uint8_t expected_func,
                                uint16_t expected_count, uint16_t *out_regs,
                                uint8_t *out_exception_code)
{
    if (!frame || frame_len < 5 || !out_regs) {
        return MODBUS_ERR_FRAME;
    }

    uint16_t calc_crc = modbus_crc16(frame, frame_len - 2);
    uint16_t rx_crc = (uint16_t)frame[frame_len - 2] |
                      ((uint16_t)frame[frame_len - 1] << 8);
    if (calc_crc != rx_crc) {
        return MODBUS_ERR_CRC;
    }

    if (frame[0] != expected_slave) {
        return MODBUS_ERR_FRAME;
    }

    /* Exception reply: top bit of function code is set */
    if (frame[1] == (uint8_t)(expected_func | 0x80U)) {
        if (out_exception_code) {
            *out_exception_code = frame[2];
        }
        return MODBUS_ERR_EXCEPTION;
    }

    if (frame[1] != expected_func) {
        return MODBUS_ERR_FRAME;
    }

    uint8_t byte_count = frame[2];
    if (byte_count != (uint8_t)(expected_count * 2U)) {
        return MODBUS_ERR_FRAME;
    }
    if (frame_len != (size_t)(3U + byte_count + 2U)) {
        return MODBUS_ERR_FRAME;
    }

    for (uint16_t i = 0; i < expected_count; i++) {
        size_t idx = 3U + (size_t)i * 2U;
        out_regs[i] = ((uint16_t)frame[idx] << 8) | (uint16_t)frame[idx + 1U];
    }
    return MODBUS_OK;
}

#ifdef ESP_PLATFORM

#include "board_config.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "modbus_rtu";

static uint32_t s_polls_ok = 0;
static uint32_t s_polls_fail = 0;
static modbus_sample_cb_t s_sample_cb = NULL;
static void *s_sample_ctx = NULL;

esp_err_t modbus_rtu_init(void)
{
    /* The offsets index into the register block that is actually read. An
       offset at or beyond the count yields a register that was never filled,
       so the record would carry a plausible but meaningless value. */
    if (CONFIG_MODBUS_OFFSET_TEMP >= CONFIG_MODBUS_REG_COUNT ||
        CONFIG_MODBUS_OFFSET_RH   >= CONFIG_MODBUS_REG_COUNT ||
        CONFIG_MODBUS_OFFSET_DP   >= CONFIG_MODBUS_REG_COUNT) {
        ESP_LOGE(TAG, "Register map invalid: offsets %d/%d/%d must all be below the count %d",
                 CONFIG_MODBUS_OFFSET_TEMP, CONFIG_MODBUS_OFFSET_RH,
                 CONFIG_MODBUS_OFFSET_DP, CONFIG_MODBUS_REG_COUNT);
        return ESP_ERR_INVALID_ARG;
    }
    if (CONFIG_MODBUS_REG_COUNT > 32) {
        ESP_LOGE(TAG, "Register count %d exceeds the 32-register buffer",
                 CONFIG_MODBUS_REG_COUNT);
        return ESP_ERR_INVALID_ARG;
    }
    if (CONFIG_MODBUS_DIV_TEMP == 0 || CONFIG_MODBUS_DIV_RH == 0 ||
        CONFIG_MODBUS_DIV_DP == 0) {
        ESP_LOGE(TAG, "A scaling divisor is zero; that would divide by zero");
        return ESP_ERR_INVALID_ARG;
    }

    uart_config_t cfg = {
        .baud_rate = CONFIG_MODBUS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(BOARD_MODBUS_UART_NUM,
                                        BOARD_MODBUS_UART_BUF_SIZE, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
    err = uart_param_config(BOARD_MODBUS_UART_NUM, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    return uart_set_pin(BOARD_MODBUS_UART_NUM,
                        BOARD_MODBUS_TX_GPIO,
                        BOARD_MODBUS_RX_GPIO,
                        UART_PIN_NO_CHANGE,
                        UART_PIN_NO_CHANGE);
}

static modbus_err_t modbus_transact(uint8_t slave, uint8_t func,
                                    uint16_t start_reg, uint16_t count,
                                    uint16_t *out_regs)
{
    uint8_t req[8];
    uint8_t rx[128];
    modbus_build_request(slave, func, start_reg, count, req);

    uart_flush_input(BOARD_MODBUS_UART_NUM);
    int written = uart_write_bytes(BOARD_MODBUS_UART_NUM, req, sizeof(req));
    if (written != sizeof(req)) {
        return MODBUS_ERR_IO;
    }
    if (uart_wait_tx_done(BOARD_MODBUS_UART_NUM, pdMS_TO_TICKS(100)) != ESP_OK) {
        ESP_LOGW(TAG, "Request transmission did not complete; aborting this poll");
        return MODBUS_ERR_IO;
    }

    size_t expected_len = 3U + (size_t)count * 2U + 2U;
    if (expected_len > sizeof(rx)) {
        return MODBUS_ERR_FRAME;
    }

    /* A UART reply can arrive in fragments, and a single read is not obliged to
       return the whole frame. Accumulate until the expected length is reached or
       the timeout expires; the parser then rejects anything short or corrupt. */
    size_t rx_len = 0;
    const TickType_t deadline = xTaskGetTickCount() +
                                pdMS_TO_TICKS(CONFIG_MODBUS_REPLY_TIMEOUT_MS);
    while (rx_len < expected_len) {
        const TickType_t now = xTaskGetTickCount();
        if (now >= deadline) {
            break;
        }
        const int got = uart_read_bytes(BOARD_MODBUS_UART_NUM, rx + rx_len,
                                        expected_len - rx_len, deadline - now);
        if (got <= 0) {
            break;
        }
        rx_len += (size_t)got;
    }
    if (rx_len == 0) {
        return MODBUS_ERR_TIMEOUT;
    }

    uint8_t exc = 0;
    modbus_err_t perr = modbus_parse_reply(rx, (size_t)rx_len, slave, func,
                                           count, out_regs, &exc);
    if (perr == MODBUS_ERR_EXCEPTION) {
        ESP_LOGW(TAG, "Modbus exception code 0x%02X from slave %u", exc, slave);
    } else if (perr == MODBUS_ERR_CRC) {
        ESP_LOGW(TAG, "Modbus CRC error (%d bytes); discarding frame", rx_len);
        uart_flush_input(BOARD_MODBUS_UART_NUM);
    }
    return perr;
}

#ifdef CONFIG_MODBUS_SCAN_MODE
static void modbus_run_scan(void)
{
    ESP_LOGI(TAG, "=== MODBUS SCAN MODE (registers 0..63) ===");
    for (uint16_t reg = 0; reg < 64; reg += 8) {
        uint16_t regs[8] = {0};
        modbus_err_t err = modbus_transact(CONFIG_MODBUS_SLAVE_ADDR,
                                           CONFIG_MODBUS_FUNC_CODE,
                                           reg, 8, regs);
        if (err == MODBUS_OK) {
            ESP_LOGI(TAG, "Reg %02u..%02u: %u %u %u %u %u %u %u %u",
                     reg, reg + 7,
                     regs[0], regs[1], regs[2], regs[3],
                     regs[4], regs[5], regs[6], regs[7]);
        } else {
            ESP_LOGW(TAG, "Scan reg %02u..%02u failed (err=%d)", reg, reg + 7, err);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
#endif

static void modbus_poll_task(void *arg)
{
    (void)arg;
    uint16_t regs[32];

#ifdef CONFIG_MODBUS_SCAN_MODE
    modbus_run_scan();
#endif

    while (1) {
        memset(regs, 0, sizeof(regs));
        modbus_err_t err = modbus_transact(CONFIG_MODBUS_SLAVE_ADDR,
                                           CONFIG_MODBUS_FUNC_CODE,
                                           CONFIG_MODBUS_BASE_REG,
                                           CONFIG_MODBUS_REG_COUNT,
                                           regs);
        if (err == MODBUS_OK) {
            s_polls_ok++;
            modbus_reading_t r = {0};

            int16_t raw_t = (int16_t)regs[CONFIG_MODBUS_OFFSET_TEMP];
            uint16_t raw_rh = regs[CONFIG_MODBUS_OFFSET_RH];
            int16_t raw_dp = (int16_t)regs[CONFIG_MODBUS_OFFSET_DP];

            r.t_c100 = (int16_t)(((int32_t)raw_t * 100) / CONFIG_MODBUS_DIV_TEMP);
            r.rh100  = (uint16_t)(((uint32_t)raw_rh * 100U) / (uint32_t)CONFIG_MODBUS_DIV_RH);
            r.dp_pa  = (int16_t)(raw_dp / CONFIG_MODBUS_DIV_DP);
            /* A register that parses is not automatically a measurement: mark a
               field valid only if it falls inside the instrument's range. */
            r.flags = 0;
            if (r.t_c100 >= CONFIG_MODBUS_T_MIN_C100 && r.t_c100 <= CONFIG_MODBUS_T_MAX_C100) {
                r.flags |= RECORD_FLAG_TEMP_VALID;
            } else {
                ESP_LOGW(TAG, "Temperature %d outside range; marked invalid", (int)r.t_c100);
            }
            if (r.rh100 <= 10000U) {
                r.flags |= RECORD_FLAG_RH_VALID;
            } else {
                ESP_LOGW(TAG, "Humidity %u above 100 %%RH; marked invalid", (unsigned)r.rh100);
            }
            if (r.dp_pa >= CONFIG_MODBUS_DP_MIN_PA && r.dp_pa <= CONFIG_MODBUS_DP_MAX_PA) {
                r.flags |= RECORD_FLAG_DP_VALID;
            } else {
                ESP_LOGW(TAG, "Pressure %d outside range; marked invalid", (int)r.dp_pa);
            }

            if (s_sample_cb) {
                s_sample_cb(&r, s_sample_ctx);
            }
        } else {
            s_polls_fail++;
            ESP_LOGW(TAG, "Poll failed (err=%d, ok=%lu, fail=%lu)",
                     err, (unsigned long)s_polls_ok, (unsigned long)s_polls_fail);
        }

        vTaskDelay(pdMS_TO_TICKS(CONFIG_MODBUS_POLL_INTERVAL_MS));
    }
}

esp_err_t modbus_rtu_start_task(modbus_sample_cb_t cb, void *ctx)
{
    s_sample_cb = cb;
    s_sample_ctx = ctx;
    BaseType_t ok = xTaskCreate(modbus_poll_task, "modbus_poll", 4096, NULL, 5, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void modbus_rtu_get_stats(uint32_t *polls_ok, uint32_t *polls_fail)
{
    if (polls_ok)   *polls_ok = s_polls_ok;
    if (polls_fail) *polls_fail = s_polls_fail;
}

#endif /* ESP_PLATFORM */
