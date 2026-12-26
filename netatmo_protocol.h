/*
 * Netatmo Weather Station module radio protocol (868.95 MHz, 2-FSK).
 *
 * On air:  0xAA preamble | 16-bit sync word | LEN | LEN payload bytes | CRC16
 *
 * The sync word is NOT the same for every station: 0xE712 and 0x8E4B have both
 * been observed.  The stream decoder therefore accepts any sync word that
 * follows a preamble and relies on the CRC to validate the frame.
 *
 * This module contains no hardware dependencies so it can be unit-tested
 * on a PC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* LEN byte + payload + CRC of the longest frame the decoder accepts. */
#define NETATMO_FRAME_MAX 64
#define NETATMO_LEN_MIN   4
#define NETATMO_LEN_MAX   (NETATMO_FRAME_MAX - 3)

#define NETATMO_LEN_STATUS   0x06
#define NETATMO_LEN_TEMP_HUM 0x19
#define NETATMO_LEN_CO2      0x1e /* temp/hum frame plus raw CO2 signal */
#define NETATMO_LEN_CO2_EXT  0x29 /* same, plus a second channel; very rare */
#define NETATMO_LEN_WIND     0x31

#define NETATMO_LINKS_MAX 6

/* "Signal seen by the peer" value meaning "nothing heard" (0x88). */
#define NETATMO_NO_SIGNAL (-120)

typedef enum {
    NetatmoKindModule = 0, /* module status frame only, type not known yet */
    NetatmoKindOutdoor, /* NAModule1: temperature / humidity */
    NetatmoKindIndoor, /* NAModule4: temperature / humidity / raw CO2 signal */
    NetatmoKindWind, /* NAModule2: ultrasonic anemometer */
    NetatmoKindBase, /* NAMain: polling request from the base station */
    NetatmoKindOther, /* valid CRC, undocumented payload (e.g. rain gauge) */
} NetatmoKind;

typedef enum {
    NetatmoFieldTemp = (1 << 0),
    NetatmoFieldHumidity = (1 << 1),
    NetatmoFieldWind = (1 << 2),
    NetatmoFieldBattery = (1 << 3),
    NetatmoFieldFirmware = (1 << 4),
    NetatmoFieldLink = (1 << 5),
    NetatmoFieldCo2 = (1 << 6),
} NetatmoField;

typedef struct {
    uint8_t module; /* low byte of the module ID */
    /* rtl_433 calls this the module's signal level (signed dB), but on the test
     * station it never changed and was the same for all modules. */
    uint8_t value;
} NetatmoLink;

typedef struct {
    uint32_t id;
    NetatmoKind kind;
    uint16_t sync;
    uint8_t fields;

    float temp_c;
    uint8_t humidity;
    /* Raw infrared signal, NOT ppm: it falls as CO2 rises.  See
     * netatmo_co2_ppm(). */
    uint32_t co2_raw;
    float wind_kmh;
    uint16_t wind_dir_deg; /* direction the wind comes from */
    uint16_t battery_mv;
    uint8_t firmware;
    int8_t link_db; /* probably the base's signal as heard by the module */

    NetatmoLink links[NETATMO_LINKS_MAX];
    uint8_t link_count;

    uint8_t raw[NETATMO_FRAME_MAX]; /* LEN, payload, CRC */
    uint8_t raw_size;
} NetatmoReading;

/*
 * CO2 calibration of one indoor module.  The modules send the raw signal of
 * their infrared sensor, which falls as CO2 rises:
 *     ppm = (known_ppm + OFFSET) * exp(-RATE * (raw - known_raw)) - OFFSET
 * The curve is the same for the modules measured, the level is not, so each
 * module needs one known point.
 */
typedef struct {
    uint32_t id;
    uint32_t raw; /* raw signal at the known point */
    uint16_t ppm; /* CO2 at the known point */
    uint32_t date; /* of the calibration, e.g. 20261224; 0 = unknown */
    uint32_t checked; /* last failed automatic recalibration, 0 = none */
} NetatmoCo2Cal;

/* Two modules fitted together against Netatmo's own values, 500-1560 ppm;
 * later readings up to 1900 ppm agree. */
#define NETATMO_CO2_RATE      451e-7f /* per count */
#define NETATMO_CO2_OFFSET    2000.0f /* ppm */
#define NETATMO_FRESH_AIR_PPM 420
/* The signal rises by 23500 counts from 5000 ppm, the most a module measures, to 420. */
#define NETATMO_CO2_RISE_MAX  25000

/* Estimated CO2 in ppm, clamped to 300..5000. */
uint16_t netatmo_co2_ppm(const NetatmoCo2Cal* cal, uint32_t raw);

/* True if a signal gives less CO2 than fresh air has, so the calibration is too low.
 * False if the signal is too far off to be real. */
bool netatmo_co2_below_fresh_air(const NetatmoCo2Cal* cal, uint32_t raw);

/* Received CO2 signals, to compare with a value from the Netatmo app */
typedef struct {
    uint32_t time; /* ms */
    uint32_t raw; /* 0 = none */
} NetatmoCo2Sample;

typedef struct {
    uint32_t raw; /* average */
    uint32_t lowest;
    uint32_t highest;
} NetatmoCo2Match;

/*
 * The Netatmo app shows a value that is up to 10 minutes old, so this takes the
 * average of the samples of that time.  Without any, as frames get lost, the newest
 * one counts if it is up to 20 minutes old.  False if there is none.
 */
bool netatmo_co2_match(
    const NetatmoCo2Sample* samples,
    uint8_t count,
    uint32_t now,
    NetatmoCo2Match* match);

/*
 * Parse calibration text, one module per line: ID (hex), raw signal, ppm and
 * optionally two dates as 2026-12-24: of the calibration and of the last failed
 * try to repeat it.  Anything else after the ppm is ignored, such as the rate
 * that older versions stored.
 * Lines that are not valid are skipped.  Returns the number of entries.
 */
uint8_t netatmo_co2_cal_parse(const char* text, NetatmoCo2Cal* cals, uint8_t max);

uint16_t netatmo_crc16(const uint8_t* data, size_t size);

float netatmo_fahrenheit(float celsius);

/* Decode one byte-aligned frame that starts at the LEN byte.  Returns false if
 * the CRC is wrong or a value is impossible, e.g. a battery at 49 V. */
bool netatmo_decode_frame(const uint8_t* frame, size_t size, NetatmoReading* out);

/* For a frame from a module known to be an indoor one.  With nearly empty batteries
 * (below 3.5 V) its frames without CO2 look like those of an outdoor module. */
void netatmo_as_indoor(NetatmoReading* reading);

/*
 * Where to insert a new device in a list grouped by station (same sync word):
 * the base first, then its modules by ID.  A new station goes to the end.
 */
uint8_t netatmo_list_position(
    const NetatmoReading* const* list,
    uint8_t count,
    const NetatmoReading* added);

#define NETATMO_CSV_HEADER                                              \
    "time,id,type,temperature_c,humidity_pct,co2_ppm,co2_raw,wind_kmh," \
    "wind_dir_deg,battery_mv,link_db,rssi_dbm,raw\n"

/*
 * One CSV line for a received frame.  Values the frame does not contain stay
 * empty; the last one has the raw bytes of an undocumented frame, or the numbers of
 * the modules that a base station polls.  co2_ppm is 0
 * for a module without calibration.  Returns false if the line does not fit.
 */
bool netatmo_csv_row(
    const NetatmoReading* reading,
    const char* time,
    uint16_t co2_ppm,
    int rssi,
    char* out,
    size_t size);

/* The day of a CSV file from its name: "2026-12-24.csv" gives 20261224, any other
 * name 0. */
uint32_t netatmo_csv_date(const char* name);

const char* netatmo_kind_name(NetatmoKind kind);

/* For icons: 0 (nearly empty) to 4, and 0 (no signal) to 3 */
#define NETATMO_BATTERY_FULL 4
#define NETATMO_LINK_FULL    3
uint8_t netatmo_battery_level(NetatmoKind kind, uint16_t battery_mv);
uint8_t netatmo_link_level(int link_db);

/* --- Bit stream decoder ------------------------------------------------- */

/* Shifted views of preamble + sync also look like frame starts, so one burst
 * can open half a dozen candidates; only the right one passes the CRC. */
#define NETATMO_SLOTS 16

typedef struct {
    bool strong; /* known frame length, must not be evicted */
    uint8_t size; /* expected bytes: LEN + payload + CRC */
    uint8_t count; /* bytes collected */
    uint8_t bits; /* bits in the current byte */
    uint8_t acc;
    uint16_t sync;
    uint8_t data[NETATMO_FRAME_MAX];
} NetatmoSlot;

typedef struct {
    uint64_t history;
    uint16_t learned_sync; /* from the last valid frame, 0 = none yet */
    uint16_t active; /* bit mask of slots in use */
    NetatmoSlot slots[NETATMO_SLOTS];
    /* Frames of these IDs are dropped before they are decoded.  Another thread may
     * change an entry at any time; 0 = unused.  Set after netatmo_stream_reset(). */
    const volatile uint32_t* blocked;
    uint8_t blocked_max;
} NetatmoStream;

bool netatmo_is_blocked(const volatile uint32_t* blocked, uint8_t max, uint32_t id);
/* Parse a blocklist, one ID of eight hex digits per line; anything after it is
 * ignored, as are other lines.  Unused entries become 0.  Returns the number of IDs. */
uint8_t netatmo_blocklist_parse(const char* text, volatile uint32_t* blocked, uint8_t max);

typedef void (*NetatmoFrameCallback)(const NetatmoReading* reading, void* context);

void netatmo_stream_reset(NetatmoStream* stream);
/* After a gap in the data: drops incomplete frames, keeps the learned sync word
 * and the blocklist. */
void netatmo_stream_restart(NetatmoStream* stream);

/* Feed demodulated bytes at any bit alignment (MSB first). */
void netatmo_stream_feed(
    NetatmoStream* stream,
    const uint8_t* data,
    size_t size,
    NetatmoFrameCallback callback,
    void* context);
