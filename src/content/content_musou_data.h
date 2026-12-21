/* ============================================================================
 * content_musou_data.h - 23-Slot Musou Mode Static Tables (PS2 Special Parity)
 *
 * All stock prefix rows (0..16 / 0..203 / 0..18) byte-verified against TW PC.
 * ============================================================================ */
#ifndef SM5_CONTENT_MUSOU_DATA_H
#define SM5_CONTENT_MUSOU_DATA_H

#include <stdint.h>

static const uint8_t k_musou_stage_scenario[23][6] = {
    {  1u,  3u,  8u, 13u, 22u, 43u }, /*   0 */
    {  0u,  8u, 13u, 15u, 29u, 41u }, /*   1 */
    { 15u, 26u, 29u, 35u, 43u, 12u }, /*   2 */
    {  8u, 13u, 15u, 22u, 38u, 41u }, /*   3 */
    {  1u,  8u, 15u, 26u, 38u, 43u }, /*   4 */
    {  1u,  6u, 10u, 16u, 19u, 33u }, /*   5 */
    { 10u, 19u, 29u, 33u, 39u, 42u }, /*   6 */
    {  6u, 10u, 16u, 18u, 34u, 42u }, /*   7 */
    { 16u, 19u, 23u, 29u, 39u, 42u }, /*   8 */
    {  0u,  1u,  4u, 20u, 30u, 24u }, /*   9 */
    {  1u, 14u, 18u, 27u, 34u, 36u }, /*  10 */
    {  0u,  1u,  8u, 16u, 31u, 44u }, /*  11 */
    {  0u,  3u,  7u, 14u, 34u, 36u }, /*  12 */
    { 14u, 16u, 18u, 27u, 36u, 44u }, /*  13 */
    {  0u,  7u, 14u, 18u, 34u, 44u }, /*  14 */
    {  5u, 25u, 21u, 37u, 32u, 11u }, /*  15 */
    {  5u,  9u, 40u, 17u, 28u,  2u }, /*  16 */
    {  3u, 52u, 29u, 60u, 61u, 59u }, /*  17 */
    { 51u, 15u, 26u, 35u, 57u, 61u }, /*  18 */
    { 16u, 19u, 23u, 56u, 29u, 33u }, /*  19 */
    {  0u, 50u, 62u, 10u, 23u, 29u }, /*  20 */
    { 53u, 54u, 55u, 27u, 34u, 58u }, /*  21 */
    { 14u, 16u, 55u, 27u, 36u, 44u }, /*  22 */
};

static const uint8_t k_musou_intro_movie[23][6] = {
    { 0x03u, 0x04u, 0x05u, 0x07u, 0x09u, 0x0Au }, /*   0 */
    { 0x0Du, 0x0Eu, 0x10u, 0x11u, 0x13u, 0x15u }, /*   1 */
    { 0x17u, 0x19u, 0x1Au, 0x1Bu, 0x1Cu, 0x1Eu }, /*   2 */
    { 0x21u, 0x23u, 0x25u, 0x26u, 0x28u, 0x29u }, /*   3 */
    { 0x2Bu, 0x2Du, 0x2Eu, 0x30u, 0x32u, 0x33u }, /*   4 */
    { 0x35u, 0x36u, 0x38u, 0x3Au, 0x3Cu, 0x3Du }, /*   5 */
    { 0x3Fu, 0x41u, 0x42u, 0x44u, 0x46u, 0x47u }, /*   6 */
    { 0x49u, 0x4Au, 0x4Cu, 0x4Eu, 0x4Fu, 0x51u }, /*   7 */
    { 0x53u, 0x55u, 0x56u, 0x57u, 0x59u, 0x5Bu }, /*   8 */
    { 0x5Du, 0x5Eu, 0x60u, 0x62u, 0x63u, 0x65u }, /*   9 */
    { 0x67u, 0x69u, 0x6Bu, 0x6Cu, 0x6Du, 0x6Fu }, /*  10 */
    { 0x71u, 0x73u, 0x74u, 0x75u, 0x77u, 0x79u }, /*  11 */
    { 0x7Bu, 0x7Du, 0x7Eu, 0x80u, 0x81u, 0x83u }, /*  12 */
    { 0x85u, 0x87u, 0x89u, 0x8Au, 0x8Bu, 0x8Cu }, /*  13 */
    { 0x8Fu, 0x91u, 0x92u, 0x93u, 0x95u, 0x97u }, /*  14 */
    { 0x99u, 0x9Bu, 0x9Cu, 0x9Eu, 0xA0u, 0xA1u }, /*  15 */
    { 0xA3u, 0xA5u, 0xA6u, 0xA8u, 0xA9u, 0xAAu }, /*  16 */
    { 0xCBu, 0xCDu, 0xCEu, 0xD0u, 0xD2u, 0xD3u }, /*  17 */
    { 0xC1u, 0xC3u, 0xC4u, 0xC6u, 0xC7u, 0xC9u }, /*  18 */
    { 0xDFu, 0xE0u, 0xE1u, 0xE2u, 0xE4u, 0xE6u }, /*  19 */
    { 0xD5u, 0xD6u, 0xD8u, 0xD9u, 0xDBu, 0xDDu }, /*  20 */
    { 0xE9u, 0xEBu, 0xEDu, 0xEEu, 0xEFu, 0xF0u }, /*  21 */
    { 0xF3u, 0xF5u, 0xF7u, 0xF8u, 0xF9u, 0xFBu }, /*  22 */
};

static const uint8_t k_musou_post_battle_movie[23][6] = {
    { 0xFFu, 0xFFu, 0xFFu, 0x08u, 0xFFu, 0x0Bu }, /*   0 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*   1 */
    { 0x18u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x1Fu }, /*   2 */
    { 0x22u, 0xFFu, 0xFFu, 0x27u, 0xFFu, 0xFFu }, /*   3 */
    { 0xFFu, 0xFFu, 0xFFu, 0x31u, 0xFFu, 0xFFu }, /*   4 */
    { 0xFFu, 0x37u, 0x39u, 0xFFu, 0xFFu, 0xFFu }, /*   5 */
    { 0xFFu, 0xFFu, 0x43u, 0x45u, 0xFFu, 0xFFu }, /*   6 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x50u, 0xFFu }, /*   7 */
    { 0xFFu, 0xFFu, 0xFFu, 0x58u, 0xFFu, 0xFFu }, /*   8 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*   9 */
    { 0xFFu, 0x6Au, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  10 */
    { 0x72u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  11 */
    { 0x7Cu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  12 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  13 */
    { 0x90u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  14 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  15 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xABu }, /*  16 */
    { 0xFFu, 0xFFu, 0xFFu, 0xD1u, 0xFFu, 0xFFu }, /*  17 */
    { 0xFFu, 0xFFu, 0xC5u, 0xFFu, 0xC8u, 0xFFu }, /*  18 */
    { 0xFFu, 0xFFu, 0xFFu, 0xE3u, 0xFFu, 0xE7u }, /*  19 */
    { 0xFFu, 0xFFu, 0xFFu, 0xDAu, 0xFFu, 0xFFu }, /*  20 */
    { 0xFFu, 0xECu, 0xFFu, 0xFFu, 0xFFu, 0xF1u }, /*  21 */
    { 0xFFu, 0xF6u, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  22 */
};

static const uint8_t k_musou_post_result_movie[23][6] = {
    { 0xFFu, 0xFFu, 0x06u, 0xFFu, 0xFFu, 0xFFu }, /*   0 */
    { 0xFFu, 0x0Fu, 0xFFu, 0x12u, 0x14u, 0xFFu }, /*   1 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x1Du, 0xFFu }, /*   2 */
    { 0xFFu, 0x24u, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*   3 */
    { 0x2Cu, 0xFFu, 0x2Fu, 0xFFu, 0xFFu, 0xFFu }, /*   4 */
    { 0xFFu, 0xFFu, 0xFFu, 0x3Bu, 0xFFu, 0xFFu }, /*   5 */
    { 0x40u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*   6 */
    { 0xFFu, 0x4Bu, 0x4Du, 0xFFu, 0xFFu, 0xFFu }, /*   7 */
    { 0x54u, 0xFFu, 0xFFu, 0xFFu, 0x5Au, 0xFFu }, /*   8 */
    { 0xFFu, 0x5Fu, 0x61u, 0xFFu, 0x64u, 0xFFu }, /*   9 */
    { 0x68u, 0xFFu, 0xFFu, 0xFFu, 0x6Eu, 0xFFu }, /*  10 */
    { 0xFFu, 0xFFu, 0xFFu, 0x76u, 0x78u, 0xFFu }, /*  11 */
    { 0xFFu, 0xFFu, 0x7Fu, 0xFFu, 0x82u, 0xFFu }, /*  12 */
    { 0x86u, 0x88u, 0xFFu, 0xFFu, 0xFFu, 0x8Du }, /*  13 */
    { 0xFFu, 0xFFu, 0xFFu, 0x94u, 0x96u, 0xFFu }, /*  14 */
    { 0x9Au, 0xFFu, 0x9Du, 0x9Fu, 0xFFu, 0xFFu }, /*  15 */
    { 0xA4u, 0xFFu, 0xA7u, 0xFFu, 0xFFu, 0xFFu }, /*  16 */
    { 0xCCu, 0xFFu, 0xCFu, 0xFFu, 0xFFu, 0xFFu }, /*  17 */
    { 0xC2u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  18 */
    { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xE5u, 0xFFu }, /*  19 */
    { 0xFFu, 0xD7u, 0xFFu, 0xFFu, 0xDCu, 0xFFu }, /*  20 */
    { 0xEAu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu }, /*  21 */
    { 0xF4u, 0xFFu, 0xFFu, 0xFFu, 0xFAu, 0xFFu }, /*  22 */
};

static const uint8_t k_musou_ending_movie[23] = {
    0x0Cu, 0x16u, 0x20u, 0x2Au, 0x34u, 0x3Eu, 0x48u, 0x52u,
    0x5Cu, 0x66u, 0x70u, 0x7Au, 0x84u, 0x8Eu, 0x98u, 0xA2u,
    0xACu, 0xD4u, 0xCAu, 0xE8u, 0xDEu, 0xF2u, 0xFCu,
};

static const uint8_t k_musou_officer_mask[23][6][3] = {
    { {0u,0u,0u}, {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot  0 */
    { {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot  1 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot  2 */
    { {0u,1u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {1u,1u,1u} }, /* slot  3 */
    { {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,1u,1u} }, /* slot  4 */
    { {0u,1u,0u}, {0u,0u,1u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,1u} }, /* slot  5 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot  6 */
    { {0u,0u,1u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {1u,1u,1u} }, /* slot  7 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {1u,1u,1u} }, /* slot  8 */
    { {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot  9 */
    { {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot 10 */
    { {0u,1u,0u}, {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,0u,0u}, {1u,1u,1u} }, /* slot 11 */
    { {0u,1u,0u}, {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {1u,1u,1u} }, /* slot 12 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,0u,0u}, {1u,1u,1u} }, /* slot 13 */
    { {0u,1u,0u}, {0u,1u,0u}, {0u,0u,0u}, {0u,1u,0u}, {0u,1u,0u}, {0u,1u,1u} }, /* slot 14 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,1u} }, /* slot 15 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,1u,1u} }, /* slot 16 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 17 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 18 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 19 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 20 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 21 */
    { {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u}, {0u,0u,0u} }, /* slot 22 */
};

static const uint8_t k_narration_cast_layout[276][5] = {
    {  0u, 35u, 41u, 41u, 41u }, {  2u,  0u,  4u, 35u, 41u }, {  2u,  9u, 14u,  4u, 41u },
    {  1u, 16u, 14u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  1u,  4u, 36u, 41u, 41u },
    {  0u,  4u, 41u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u },
    {  1u, 29u,  0u, 41u, 41u }, {  1u,  4u, 14u, 41u, 41u }, {  1u,  4u,  0u, 41u, 41u },
    {  0u, 37u, 41u, 41u, 41u }, {  1u,  4u,  1u, 41u, 41u }, {  3u, 35u,  4u, 14u,  9u },
    {  1u,  4u, 36u, 41u, 41u }, {  0u,  4u, 41u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u },
    {  0u,  4u, 41u, 41u, 41u }, {  2u, 29u, 14u,  4u, 41u }, {  2u, 29u,  4u, 14u, 41u },
    {  1u, 11u,  1u, 41u, 41u }, {  2u, 11u, 14u,  1u, 41u }, {  1u,  4u, 29u, 41u, 41u },
    {  0u,  4u, 41u, 41u, 41u }, {  1u,  4u,  2u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u },
    {  1u,  4u,  2u, 41u, 41u }, {  2u, 29u,  4u, 11u, 41u }, {  2u, 11u,  2u,  6u, 41u },
    {  1u, 11u, 14u, 41u, 41u }, {  0u,  2u, 41u, 41u, 41u }, {  3u, 25u,  6u,  7u, 29u },
    {  1u,  4u, 14u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  0u,  2u, 41u, 41u, 41u },
    {  2u, 37u, 35u, 16u, 41u }, {  1u,  4u, 36u, 41u, 41u }, {  0u,  4u, 41u, 41u, 41u },
    {  1u, 14u,  4u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  3u,  3u,  4u, 14u,  5u },
    {  2u, 29u,  4u, 14u, 41u }, {  0u,  3u, 41u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u },
    {  1u,  4u,  3u, 41u, 41u }, {  2u, 29u, 14u,  3u, 41u }, {  0u,  3u, 41u, 41u, 41u },
    {  0u, 35u, 41u, 41u, 41u }, {  3u,  4u,  9u, 14u, 36u }, {  2u,  9u, 14u,  4u, 41u },
    {  1u,  4u, 36u, 41u, 41u }, {  0u,  4u, 41u, 41u, 41u }, {  1u, 29u,  4u, 41u, 41u },
    {  2u, 29u,  4u, 14u, 41u }, {  0u,  4u, 41u, 41u, 41u }, {  2u, 29u, 14u,  4u, 41u },
    {  0u,  4u, 41u, 41u, 41u }, {  1u, 29u, 14u, 41u, 41u }, {  1u,  4u, 14u, 41u, 41u },
    {  0u, 35u, 41u, 41u, 41u }, {  1u,  9u,  5u, 41u, 41u }, {  0u,  9u, 41u, 41u, 41u },
    {  1u, 28u,  5u, 41u, 41u }, {  0u, 28u, 41u, 41u, 41u }, {  3u, 36u,  4u,  5u, 28u },
    {  2u, 28u,  4u,  5u, 41u }, {  2u, 14u,  5u,  4u, 41u }, {  1u,  4u, 14u, 41u, 41u },
    {  1u, 28u, 14u, 41u, 41u }, {  1u, 28u,  5u, 41u, 41u }, {  2u, 28u,  5u, 14u, 41u },
    {  2u, 36u,  4u, 28u, 41u }, {  0u,  6u, 41u, 41u, 41u }, {  2u, 14u, 29u,  4u, 41u },
    {  1u, 14u,  6u, 41u, 41u }, {  1u, 11u,  6u, 41u, 41u }, {  2u,  4u, 29u, 11u, 41u },
    {  1u, 24u,  6u, 41u, 41u }, {  1u, 29u, 14u, 41u, 41u }, {  2u, 14u, 29u,  4u, 41u },
    {  0u,  6u, 41u, 41u, 41u }, {  2u,  4u,  6u, 29u, 41u }, {  1u, 29u,  6u, 41u, 41u },
    {  3u,  7u,  4u, 14u,  9u }, {  1u, 28u,  7u, 41u, 41u }, {  2u, 14u, 28u,  7u, 41u },
    {  1u,  4u, 36u, 41u, 41u }, {  1u, 28u, 29u, 41u, 41u }, {  2u,  4u, 14u, 29u, 41u },
    {  2u,  4u, 29u, 14u, 41u }, {  1u, 14u,  7u, 41u, 41u }, {  2u,  4u, 29u, 14u, 41u },
    {  2u, 11u, 14u,  7u, 41u }, {  2u, 29u, 14u,  7u, 41u }, {  1u, 14u,  7u, 41u, 41u },
    {  0u,  8u, 41u, 41u, 41u }, {  1u,  4u,  8u, 41u, 41u }, {  2u, 14u, 29u,  4u, 41u },
    {  1u, 11u, 14u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  1u,  3u,  8u, 41u, 41u },
    {  0u, 11u, 41u, 41u, 41u }, {  1u,  8u,  6u, 41u, 41u }, {  2u, 11u, 14u,  4u, 41u },
    {  2u,  8u,  6u, 29u, 41u }, {  1u, 29u,  4u, 41u, 41u }, {  3u,  7u, 29u,  6u,  8u },
    {  0u, 37u, 41u, 41u, 41u }, {  0u,  9u, 41u, 41u, 41u }, {  0u, 35u, 41u, 41u, 41u },
    {  1u, 36u,  9u, 41u, 41u }, {  1u, 35u,  9u, 41u, 41u }, {  1u, 16u,  9u, 41u, 41u },
    {  1u, 14u,  9u, 41u, 41u }, {  1u,  9u, 14u, 41u, 41u }, {  1u, 14u,  9u, 41u, 41u },
    {  1u,  4u, 14u, 41u, 41u }, {  1u,  4u,  9u, 41u, 41u }, {  0u,  9u, 41u, 41u, 41u },
    {  3u, 35u,  9u, 14u,  4u }, {  0u, 10u, 41u, 41u, 41u }, {  0u,  4u, 41u, 41u, 41u },
    {  1u, 14u, 10u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u }, {  0u, 14u, 41u, 41u, 41u },
    {  2u, 29u, 14u,  4u, 41u }, {  1u, 14u, 13u, 41u, 41u }, {  1u, 11u, 14u, 41u, 41u },
    {  0u, 14u, 41u, 41u, 41u }, {  1u,  4u, 14u, 41u, 41u }, {  1u, 14u, 10u, 41u, 41u },
    {  0u, 37u, 41u, 41u, 41u }, {  2u, 12u, 14u, 11u, 41u }, {  0u, 35u, 41u, 41u, 41u },
    {  2u, 12u, 14u, 11u, 41u }, {  3u,  4u, 14u, 12u, 11u }, {  1u, 14u, 11u, 41u, 41u },
    {  2u, 12u, 14u, 11u, 41u }, {  3u,  4u, 29u, 14u, 11u }, {  2u, 29u, 14u,  4u, 41u },
    {  0u, 11u, 41u, 41u, 41u }, {  1u, 29u,  4u, 41u, 41u }, {  2u, 14u,  4u, 11u, 41u },
    {  0u, 37u, 41u, 41u, 41u }, {  0u, 12u, 41u, 41u, 41u }, {  2u, 11u, 12u, 14u, 41u },
    {  3u, 16u,  4u, 14u, 12u }, {  2u,  4u, 14u, 12u, 41u }, {  0u, 14u, 41u, 41u, 41u },
    {  2u, 12u, 14u,  4u, 41u }, {  2u,  4u, 11u, 14u, 41u }, {  2u,  4u, 29u, 14u, 41u },
    {  2u, 11u, 14u, 12u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  0u, 12u, 41u, 41u, 41u },
    {  0u, 13u, 41u, 41u, 41u }, {  1u, 14u, 13u, 41u, 41u }, {  2u, 29u, 14u,  4u, 41u },
    {  2u, 14u, 10u, 13u, 41u }, {  1u, 14u, 13u, 41u, 41u }, {  0u, 14u, 41u, 41u, 41u },
    {  2u, 29u,  4u, 14u, 41u }, {  1u, 14u, 13u, 41u, 41u }, {  1u, 11u, 14u, 41u, 41u },
    {  2u, 29u, 14u,  4u, 41u }, {  1u, 14u,  4u, 41u, 41u }, {  0u, 13u, 41u, 41u, 41u },
    {  0u, 37u, 41u, 41u, 41u }, {  0u, 14u, 41u, 41u, 41u }, {  1u,  4u, 14u, 41u, 41u },
    {  2u,  4u, 11u, 14u, 41u }, {  2u,  4u, 12u, 14u, 41u }, {  2u,  4u, 11u, 14u, 41u },
    {  2u,  4u, 29u, 14u, 41u }, {  0u, 14u, 41u, 41u, 41u }, {  3u, 11u,  4u, 29u, 14u },
    {  0u, 14u, 41u, 41u, 41u }, {  1u, 29u, 14u, 41u, 41u }, {  1u, 14u,  4u, 41u, 41u },
    {  2u, 16u, 35u, 15u, 41u }, {  2u, 16u, 15u, 14u, 41u }, {  1u,  4u, 14u, 41u, 41u },
    {  2u,  4u, 16u, 15u, 41u }, {  1u,  4u, 14u, 41u, 41u }, {  2u, 16u, 14u, 15u, 41u },
    {  2u,  3u, 15u, 16u, 41u }, {  0u, 15u, 41u, 41u, 41u }, {  2u,  3u, 16u, 15u, 41u },
    {  0u,  4u, 41u, 41u, 41u }, {  1u,  4u, 15u, 41u, 41u }, {  1u, 16u, 15u, 41u, 41u },
    {  2u, 35u, 15u, 16u, 41u }, {  1u, 14u, 16u, 41u, 41u }, {  0u, 16u, 41u, 41u, 41u },
    {  1u,  4u, 36u, 41u, 41u }, {  1u,  4u, 16u, 41u, 41u }, {  0u, 16u, 41u, 41u, 41u },
    {  0u, 16u, 41u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u }, {  0u, 16u, 41u, 41u, 41u },
    {  1u, 35u, 37u, 41u, 41u }, {  0u, 16u, 41u, 41u, 41u }, {  3u, 16u,  4u, 14u, 29u },
    {  0u,  4u, 41u, 41u, 41u }, {  1u, 16u, 22u, 41u, 41u }, {  1u, 36u,  4u, 41u, 41u },
    {  0u, 22u, 41u, 41u, 41u }, {  2u,  4u, 14u, 29u, 41u }, {  1u, 11u, 22u, 41u, 41u },
    {  1u,  4u, 22u, 41u, 41u }, {  0u, 22u, 41u, 41u, 41u }, {  3u, 25u,  7u, 29u,  6u },
    {  0u, 14u, 41u, 41u, 41u }, {  1u, 14u, 22u, 41u, 41u }, {  1u,  2u, 22u, 41u, 41u },
    {  1u, 36u,  4u, 41u, 41u }, {  2u, 36u,  4u, 20u, 41u }, {  1u, 36u,  4u, 41u, 41u },
    {  1u, 14u, 29u, 41u, 41u }, {  2u,  4u, 14u, 29u, 41u }, {  1u, 18u, 20u, 41u, 41u },
    {  2u, 22u, 14u, 13u, 41u }, {  1u, 22u, 20u, 41u, 41u }, {  3u, 29u, 14u, 13u,  6u },
    {  0u,  2u, 41u, 41u, 41u }, {  3u, 32u, 13u, 10u, 14u }, {  0u, 20u, 41u, 41u, 41u },
    {  2u,  9u, 28u, 29u, 41u }, {  1u,  8u, 27u, 41u, 41u }, {  2u,  4u, 14u, 29u, 41u },
    {  1u, 14u, 29u, 41u, 41u }, {  0u,  4u, 41u, 41u, 41u }, {  1u,  3u, 27u, 41u, 41u },
    {  1u,  4u, 29u, 41u, 41u }, {  1u,  8u, 27u, 41u, 41u }, {  2u,  4u, 11u, 29u, 41u },
    {  2u, 11u,  8u, 27u, 41u }, {  1u, 11u, 14u, 41u, 41u }, {  1u,  8u, 27u, 41u, 41u },
    {  0u, 37u, 41u, 41u, 41u }, {  1u, 23u, 28u, 41u, 41u }, {  3u, 36u, 35u, 16u,  4u },
    {  1u, 23u, 28u, 41u, 41u }, {  1u,  4u, 28u, 41u, 41u }, {  2u, 16u, 28u, 23u, 41u },
    {  1u,  4u, 28u, 41u, 41u }, {  0u, 23u, 41u, 41u, 41u }, {  2u,  4u, 14u, 29u, 41u },
    {  1u, 29u, 23u, 41u, 41u }, {  1u, 14u, 29u, 41u, 41u }, {  0u, 23u, 41u, 41u, 41u },
    {  3u, 37u, 35u, 36u,  4u }, {  1u,  4u, 30u, 41u, 41u }, {  1u,  4u, 30u, 41u, 41u },
    {  0u, 14u, 41u, 41u, 41u }, {  2u,  4u, 29u, 14u, 41u }, {  0u, 29u, 41u, 41u, 41u },
    {  0u, 14u, 41u, 41u, 41u }, {  3u, 20u, 18u, 31u, 30u }, {  2u,  4u, 14u, 29u, 41u },
    {  1u, 11u, 14u, 41u, 41u }, {  2u, 29u,  4u, 14u, 41u }, {  0u, 30u, 41u, 41u, 41u },
    {  1u,  4u, 14u, 41u, 41u }, {  0u, 40u, 41u, 41u, 41u }, {  2u,  4u, 29u, 14u, 41u },
    {  1u, 13u, 40u, 41u, 41u }, {  2u,  4u, 29u, 14u, 41u }, {  1u, 11u, 29u, 41u, 41u },
    {  1u,  4u, 14u, 41u, 41u }, {  1u, 13u, 40u, 41u, 41u }, {  3u, 11u, 14u, 29u,  6u },
    {  1u,  4u, 40u, 41u, 41u }, {  1u,  4u, 14u, 41u, 41u }, {  1u, 13u, 40u, 41u, 41u },
};

static const float k_narration_map_coords[29][2] = {
    { 1440.0f, 310.0f }, /* bg  0 */
    { 1192.0f, 396.0f }, /* bg  1 */
    { 1576.0f, 402.0f }, /* bg  2 */
    { 1720.0f, 498.0f }, /* bg  3 */
    { 1634.0f, 482.0f }, /* bg  4 */
    { 1354.0f, 372.0f }, /* bg  5 */
    { 1314.0f, 412.0f }, /* bg  6 */
    { 1308.0f, 494.0f }, /* bg  7 */
    { 1428.0f, 532.0f }, /* bg  8 */
    {  802.0f, 534.0f }, /* bg  9 */
    { 1366.0f, 550.0f }, /* bg 10 */
    { 1518.0f, 458.0f }, /* bg 11 */
    {  824.0f, 454.0f }, /* bg 12 */
    { 1220.0f, 468.0f }, /* bg 13 */
    { 1148.0f, 550.0f }, /* bg 14 */
    {  858.0f, 460.0f }, /* bg 15 */
    { 1534.0f, 494.0f }, /* bg 16 */
    { 1500.0f, 428.0f }, /* bg 17 */
    {  876.0f, 410.0f }, /* bg 18 */
    {    0.0f,   0.0f }, /* bg 19 */
    {    0.0f,   0.0f }, /* bg 20 */
    {    0.0f,   0.0f }, /* bg 21 */
    {    0.0f,   0.0f }, /* bg 22 */
    {    0.0f,   0.0f }, /* bg 23 */
    { 1680.0f, 488.0f }, /* bg 24 */
    { 1384.0f, 336.0f }, /* bg 25 */
    { 1024.0f, 396.0f }, /* bg 26 */
    { 1584.0f, 476.0f }, /* bg 27 */
    {  796.0f, 376.0f }, /* bg 28 */
};

static const float k_stsel_anchors[23] = {
    0.5000000f, /* slot  0 */
    0.5976562f, /* slot  1 */
    0.5000000f, /* slot  2 */
    0.3828125f, /* slot  3 */
    0.5000000f, /* slot  4 */
    0.5000000f, /* slot  5 */
    0.5000000f, /* slot  6 */
    0.5000000f, /* slot  7 */
    0.5000000f, /* slot  8 */
    0.5976562f, /* slot  9 */
    0.3828125f, /* slot 10 */
    0.5976562f, /* slot 11 */
    0.3828125f, /* slot 12 */
    0.5000000f, /* slot 13 */
    0.5000000f, /* slot 14 */
    0.5000000f, /* slot 15 */
    0.5000000f, /* slot 16 */
    0.4687500f, /* slot 17 */
    0.5000000f, /* slot 18 */
    0.4843750f, /* slot 19 */
    0.5000000f, /* slot 20 */
    0.4843750f, /* slot 21 */
    0.4921880f, /* slot 22 */
};

#endif /* SM5_CONTENT_MUSOU_DATA_H */
