/* ============================================================================
 * content_gallery_data.h - 410-Slot Movie Gallery & 43-Track BGM Static Tables
 * ============================================================================ */
#ifndef SM5_CONTENT_GALLERY_DATA_H
#define SM5_CONTENT_GALLERY_DATA_H

#include <stdint.h>

#define CONTENT_GALLERY_MOVIE_SLOTS 410u
#define CONTENT_GALLERY_MOVIE_IDS   256u
#define CONTENT_GALLERY_BGM_COUNT    43u

/* Sparse gallery_slot (10*cid + k) -> movie_id (0xFF = unused hole) */
static const uint8_t k_gallery_movie_id_table[CONTENT_GALLERY_MOVIE_SLOTS] = {
    0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, /* cid= 0 */
    0x0Du, 0x0Eu, 0x0Fu, 0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x15u, 0x16u, /* cid= 1 */
    0x17u, 0x18u, 0x19u, 0x1Au, 0x1Bu, 0x1Cu, 0x1Du, 0x1Eu, 0x1Fu, 0x20u, /* cid= 2 */
    0x21u, 0x22u, 0x23u, 0x24u, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2Au, /* cid= 3 */
    0x2Bu, 0x2Cu, 0x2Du, 0x2Eu, 0x2Fu, 0x30u, 0x31u, 0x32u, 0x33u, 0x34u, /* cid= 4 */
    0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, /* cid= 5 */
    0x3Fu, 0x40u, 0x41u, 0x42u, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, /* cid= 6 */
    0x49u, 0x4Au, 0x4Bu, 0x4Cu, 0x4Du, 0x4Eu, 0x4Fu, 0x50u, 0x51u, 0x52u, /* cid= 7 */
    0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au, 0x5Bu, 0x5Cu, /* cid= 8 */
    0x5Du, 0x5Eu, 0x5Fu, 0x60u, 0x61u, 0x62u, 0x63u, 0x64u, 0x65u, 0x66u, /* cid= 9 */
    0x67u, 0x68u, 0x69u, 0x6Au, 0x6Bu, 0x6Cu, 0x6Du, 0x6Eu, 0x6Fu, 0x70u, /* cid=10 */
    0x71u, 0x72u, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au, /* cid=11 */
    0x7Bu, 0x7Cu, 0x7Du, 0x7Eu, 0x7Fu, 0x80u, 0x81u, 0x82u, 0x83u, 0x84u, /* cid=12 */
    0x85u, 0x86u, 0x87u, 0x88u, 0x89u, 0x8Au, 0x8Bu, 0x8Cu, 0x8Du, 0x8Eu, /* cid=13 */
    0x8Fu, 0x90u, 0x91u, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, /* cid=14 */
    0x99u, 0x9Au, 0x9Bu, 0x9Cu, 0x9Du, 0x9Eu, 0x9Fu, 0xA0u, 0xA1u, 0xA2u, /* cid=15 */
    0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xABu, 0xACu, /* cid=16 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=17 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=18 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=19 */
    0xC1u, 0xC2u, 0xC3u, 0xC4u, 0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, /* cid=20 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=21 */
    0xCBu, 0xCCu, 0xCDu, 0xCEu, 0xCFu, 0xD0u, 0xD1u, 0xD2u, 0xD3u, 0xD4u, /* cid=22 */
    0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xDBu, 0xDCu, 0xDDu, 0xDEu, /* cid=23 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=24 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=25 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=26 */
    0xDFu, 0xE0u, 0xE1u, 0xE2u, 0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, /* cid=27 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=28 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=29 */
    0xE9u, 0xEAu, 0xEBu, 0xECu, 0xEDu, 0xEEu, 0xEFu, 0xF0u, 0xF1u, 0xF2u, /* cid=30 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=31 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=32 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=33 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=34 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=35 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=36 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=37 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=38 */
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, /* cid=39 */
    0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFBu, 0xFCu, /* cid=40 */
};

/* SP 60 movie thumbnail UV entries (tex[45] = 4096x2048 DXT1, 10x6 grid of 368x240) */
static const uint16_t k_gallery_thumb_uv_sp[60][8] = {
    { 45u, 301u,    0u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 302u,  368u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 303u,  736u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 304u, 1104u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 305u, 1472u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 306u, 1840u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 307u, 2208u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 308u, 2576u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 309u, 2944u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 310u, 3312u,    0u, 368u, 240u, 4096u, 2048u },
    { 45u, 311u,    0u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 312u,  368u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 313u,  736u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 314u, 1104u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 315u, 1472u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 316u, 1840u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 317u, 2208u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 318u, 2576u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 319u, 2944u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 320u, 3312u,  240u, 368u, 240u, 4096u, 2048u },
    { 45u, 321u,    0u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 322u,  368u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 323u,  736u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 324u, 1104u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 325u, 1472u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 326u, 1840u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 327u, 2208u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 328u, 2576u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 329u, 2944u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 330u, 3312u,  480u, 368u, 240u, 4096u, 2048u },
    { 45u, 331u,    0u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 332u,  368u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 333u,  736u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 334u, 1104u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 335u, 1472u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 336u, 1840u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 337u, 2208u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 338u, 2576u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 339u, 2944u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 340u, 3312u,  720u, 368u, 240u, 4096u, 2048u },
    { 45u, 341u,    0u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 342u,  368u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 343u,  736u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 344u, 1104u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 345u, 1472u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 346u, 1840u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 347u, 2208u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 348u, 2576u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 349u, 2944u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 350u, 3312u,  960u, 368u, 240u, 4096u, 2048u },
    { 45u, 351u,    0u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 352u,  368u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 353u,  736u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 354u, 1104u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 355u, 1472u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 356u, 1840u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 357u, 2208u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 358u, 2576u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 359u, 2944u, 1200u, 368u, 240u, 4096u, 2048u },
    { 45u, 360u, 3312u, 1200u, 368u, 240u, 4096u, 2048u },
};

/* Sound Test track_slot (0..42) -> bgm_id */
static const uint8_t k_gallery_bgm_id_table[CONTENT_GALLERY_BGM_COUNT] = {
     0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u,  8u,  9u,
    10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u,
    20u, 21u, 22u, 23u, 24u, 33u, 37u, 38u, 39u, 25u,
    31u, 32u, 26u, 27u, 28u, 29u, 30u, 36u, 34u, 35u,
    40u, 41u, 42u,
};

#endif /* SM5_CONTENT_GALLERY_DATA_H */
