/*
 * Reads back the CSV files written by the app: statistics for each module and
 * the recent course of its values.  No Flipper dependencies, see tests/.
 */
#pragma once

#include "netatmo_protocol.h"

/* Values are kept in tenths, so that long sums stay exact.  To add one, such as
 * rain, extend netatmo_record_parse() and the units[] and labels[] in the app. */
typedef enum {
    NetatmoMetricTemp, /* degrees C */
    NetatmoMetricCo2, /* ppm */
    NetatmoMetricHumidity, /* % */
    NetatmoMetricWind, /* km/h */
    NetatmoMetricCount,
} NetatmoMetric;

typedef struct {
    uint32_t time; /* seconds since 2000-01-01 on the Flipper's clock */
    uint32_t id;
    NetatmoKind kind;
    uint8_t metrics; /* bit mask of the values present */
    int32_t value[NetatmoMetricCount];
    uint32_t co2_raw; /* 0 = none */
    int16_t rssi; /* dBm at the Flipper, 0 = unknown */
} NetatmoRecord;

uint32_t netatmo_time(int year, int month, int day, int hour, int minute, int second);
/* "2026-12-24 08:15" */
void netatmo_time_format(uint32_t time, char* out, size_t size);
/* "24 Dec 08:15", or "24 Dec 2026 08:15" with the year */
void netatmo_time_pretty(uint32_t time, bool year, char* out, size_t size);

/* "2026-12-24 08:15:30,...": only the time.  False if the line starts otherwise. */
bool netatmo_record_time(const char* line, uint32_t* time);
/* Parse one line; the raw bytes at its end are not needed.  False for the header,
 * incomplete and damaged lines. */
bool netatmo_record_parse(const char* line, NetatmoRecord* record);
/* Work out CO2 with the current calibration, so that values from before and after
 * a new calibration can be compared.  Without one, the saved ppm stays. */
void netatmo_record_calibrate(NetatmoRecord* record, const NetatmoCo2Cal* cals, uint8_t count);

/* Finds the lowest CO2 level of a module, i.e. the highest raw signal, that two
 * readings in a row reached.  A single extreme value is ignored that way, while
 * airing a room gives several low ones.  Start with only the ID set, and add the
 * records in order of time. */
typedef struct {
    uint32_t id;
    uint32_t previous;
    uint32_t raw; /* result, 0 = none */
} NetatmoFreshAir;
void netatmo_fresh_air_add(NetatmoFreshAir* search, const NetatmoRecord* record);

/* Splits a file that is read in pieces into lines. */
typedef struct {
    char line[112]; /* longer lines are cut */
    uint8_t length;
} NetatmoLines;
typedef void (*NetatmoLineCallback)(const char* line, void* context);
void netatmo_lines_feed(
    NetatmoLines* lines,
    const char* data,
    size_t size,
    NetatmoLineCallback callback,
    void* context);

/* --- Statistics --- */

typedef struct {
    int32_t min;
    int32_t max;
    uint32_t min_time; /* when it was reached first */
    uint32_t max_time;
    int64_t sum;
    uint32_t count;
} NetatmoStats;

int32_t netatmo_tenths_fahrenheit(int32_t celsius); /* both in tenths */
int32_t netatmo_tenths_round(int32_t tenths); /* to a whole number */
int32_t netatmo_stats_average(const NetatmoStats* stats); /* 0 without values */

#define NETATMO_REPORT_MAX 32

typedef struct {
    uint32_t id;
    NetatmoKind kind;
    uint32_t first;
    uint32_t last;
    uint32_t records;
    int16_t strongest; /* dBm, 0 = unknown */
    uint32_t strongest_time;
    NetatmoStats stats[NetatmoMetricCount];
} NetatmoReportModule;

typedef struct {
    NetatmoReportModule modules[NETATMO_REPORT_MAX]; /* sorted by ID */
    uint8_t count;
    bool full; /* there were more modules */
} NetatmoReport;

/* About all devices of a finished report together */
typedef struct {
    uint32_t first;
    uint32_t last;
    uint32_t records;
    uint8_t modules;
    uint8_t bases;
    uint8_t unknown;
} NetatmoOverview;

void netatmo_report_add(NetatmoReport* report, const NetatmoRecord* record);
/* Call at the end.  Removes devices with a single record that has no values:
 * these are mostly noise that passed the checksum by chance. */
void netatmo_report_finish(NetatmoReport* report);
void netatmo_report_overview(const NetatmoReport* report, NetatmoOverview* overview);

/* --- Trend --- */

#define NETATMO_TREND_COLUMNS 90

typedef struct {
    NetatmoStats stats;
    int32_t last;
    uint32_t last_time;
    int32_t sum[NETATMO_TREND_COLUMNS];
    uint16_t count[NETATMO_TREND_COLUMNS];
} NetatmoTrendMetric;

typedef struct {
    uint32_t id;
    uint32_t start; /* covers start <= time < start + span */
    uint32_t span; /* seconds */
    NetatmoTrendMetric metrics[NetatmoMetricCount];
} NetatmoTrend;

void netatmo_trend_init(NetatmoTrend* trend, uint32_t id, uint32_t start, uint32_t span);
void netatmo_trend_add(NetatmoTrend* trend, const NetatmoRecord* record);
/* Average of one column.  False if it is empty. */
bool netatmo_trend_column(const NetatmoTrendMetric* metric, uint8_t column, int32_t* value);
/* How many columns apart two values may be to belong together: 15 minutes, since
 * CO2 comes every 5 minutes or so and a frame can get lost. */
uint8_t netatmo_trend_max_gap(const NetatmoTrend* trend);
