/* cleanroom/src/crc16.c */
#include "openlnk/crc16.h"

/* 4-bit nibble lookup table for CRC-16/CCITT (poly 0x1021, 32 B footprint) */
static const uint16_t k_crc16_nibble[16] = {
    0x0000U, 0x1021U, 0x2042U, 0x3063U,
    0x4084U, 0x50A5U, 0x60C6U, 0x70E7U,
    0x8108U, 0x9129U, 0xA14AU, 0xB16BU,
    0xC18CU, 0xD1ADU, 0xE1CEU, 0xF1EFU
};

uint16_t olnk_crc16_update(uint16_t crc, uint8_t byte) {
    crc ^= (uint16_t)((uint16_t)byte << 8U);
    crc = (uint16_t)((uint16_t)(crc << 4U) ^ k_crc16_nibble[(crc >> 12U) & 0x0FU]);
    crc = (uint16_t)((uint16_t)(crc << 4U) ^ k_crc16_nibble[(crc >> 12U) & 0x0FU]);
    return crc;
}

uint16_t olnk_crc16_ccitt(const uint8_t *data, size_t len) {
    uint16_t crc = OLNK_CRC16_INIT;
    size_t i;

    if (data == NULL) {
        return crc;
    }

    for (i = 0U; i < len; ++i) {
        crc = olnk_crc16_update(crc, data[i]);
    }
    return crc;
}

uint16_t olnk_crc16_genibus(const uint8_t *data, size_t len) {
    return (uint16_t)(olnk_crc16_ccitt(data, len) ^ OLNK_CRC16_XOROUT);
}

bool olnk_crc16_check_residue(const uint8_t *data_with_crc_be, size_t len) {
    if ((data_with_crc_be == NULL) || (len < 2U)) {
        return false;
    }
    return olnk_crc16_ccitt(data_with_crc_be, len) == OLNK_CRC16_RESIDUE_GOOD;
}
