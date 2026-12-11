#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "modbus_rtu.h"
#include "record.h"

static void test_t1_crc16_check_value(void)
{
    const uint8_t msg[] = "123456789";
    uint16_t crc = modbus_crc16(msg, 9);
    printf("T1 CRC-16(\"123456789\") = 0x%04X (expected 0x4B37)\n", crc);
    assert(crc == 0x4B37U);
}

static void test_t2_request_and_reply_layout(void)
{
    uint8_t req[8];
    size_t n = modbus_build_request(0x01, 0x03, 0x0000, 0x0003, req);
    const uint8_t expected_req[8] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x03, 0x05, 0xCB};
    assert(n == 8);
    assert(memcmp(req, expected_req, 8) == 0);

    /* Construct 11-byte reply: slave=1, func=3, bytes=6, T=245(24.5C), RH=481(48.1%), DP=12Pa */
    uint8_t reply[11] = {0x01, 0x03, 0x06, 0x00, 0xF5, 0x01, 0xE1, 0x00, 0x0C, 0x00, 0x00};
    uint16_t crc = modbus_crc16(reply, 9);
    reply[9] = (uint8_t)(crc & 0xFFU);
    reply[10] = (uint8_t)((crc >> 8) & 0xFFU);

    uint16_t regs[3] = {0};
    uint8_t exc = 0;
    modbus_err_t err = modbus_parse_reply(reply, sizeof(reply), 0x01, 0x03, 3, regs, &exc);
    assert(err == MODBUS_OK);
    assert(regs[0] == 245);
    assert(regs[1] == 481);
    assert(regs[2] == 12);
    printf("T2 Modbus request & 11-byte reply layout: PASS\n");
}

static void test_t3_corrupted_reply_rejected(void)
{
    uint8_t reply[11] = {0x01, 0x03, 0x06, 0x00, 0xF5, 0x01, 0xE1, 0x00, 0x0C, 0x00, 0x00};
    uint16_t crc = modbus_crc16(reply, 9);
    reply[9] = (uint8_t)(crc & 0xFFU);
    reply[10] = (uint8_t)((crc >> 8) & 0xFFU);

    /* Flip one bit in payload */
    reply[4] ^= 0x01U;

    uint16_t regs[3] = {0};
    uint8_t exc = 0;
    modbus_err_t err = modbus_parse_reply(reply, sizeof(reply), 0x01, 0x03, 3, regs, &exc);
    assert(err == MODBUS_ERR_CRC);
    printf("T3 Corrupted reply rejected (CRC mismatch): PASS\n");
}

static void test_t4_exception_reply_detected(void)
{
    /* Function code 0x03 | 0x80 = 0x83, exception code 0x02 (Illegal Data Address) */
    uint8_t exc_frame[5] = {0x01, 0x83, 0x02, 0x00, 0x00};
    uint16_t crc = modbus_crc16(exc_frame, 3);
    exc_frame[3] = (uint8_t)(crc & 0xFFU);
    exc_frame[4] = (uint8_t)((crc >> 8) & 0xFFU);

    uint16_t regs[3] = {0};
    uint8_t exc = 0;
    modbus_err_t err = modbus_parse_reply(exc_frame, sizeof(exc_frame), 0x01, 0x03, 3, regs, &exc);
    assert(err == MODBUS_ERR_EXCEPTION);
    assert(exc == 0x02U);
    printf("T4 Exception reply detected (exc=0x%02X): PASS\n", exc);
}

static void test_record_crc32(void)
{
    sensor_record_t rec = {
        .seq = 42,
        .node = 1,
        .flags = RECORD_FLAG_TEMP_VALID | RECORD_FLAG_RH_VALID | RECORD_FLAG_DP_VALID,
        .t_c100 = 2450,
        .rh100 = 4810,
        .dp_pa = 12,
        .uptime_ms = 182340,
    };
    record_seal(&rec);
    assert(record_verify(&rec) == true);
    rec.t_c100 += 1;
    assert(record_verify(&rec) == false);
    printf("Record 20-byte layout & CRC32 seal/verify: PASS\n");
}

int main(void)
{
    test_t1_crc16_check_value();
    test_t2_request_and_reply_layout();
    test_t3_corrupted_reply_rejected();
    test_t4_exception_reply_detected();
    test_record_crc32();
    printf("All host protocol tests passed.\n");
    return 0;
}
