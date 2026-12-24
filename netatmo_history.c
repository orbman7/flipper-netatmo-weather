#include "netatmo_history.h"

#include <stdio.h>
#include <string.h>

#define SECONDS_PER_DAY 86400u

uint32_t netatmo_time(int year, int month, int day, int hour, int minute, int second) {
    /* Years are counted from March 1996, so that the leap day comes last.  2000 to
     * 2099 have a leap year every four years. */
    uint32_t y = (uint32_t)(month > 2 ? year - 1996 : year - 1997);
    uint32_t m = (uint32_t)(month > 2 ? month - 3 : month + 9);
    uint32_t days = y * 365 + y / 4 + (153 * m + 2) / 5 + (uint32_t)day - 1;
    days -= 1401; /* 2000-01-01 */
    return days * SECONDS_PER_DAY + (uint32_t)(hour * 3600 + minute * 60 + second);
}

void netatmo_time_format(uint32_t time, char* out, size_t size) {
    uint32_t days = time / SECONDS_PER_DAY;
    uint32_t minutes = time % SECONDS_PER_DAY / 60;
    int year = 2000;
    int month = 1;
    for(;;) {
        uint32_t length = netatmo_time(year + 1, 1, 1, 0, 0, 0) / SECONDS_PER_DAY -
                          netatmo_time(year, 1, 1, 0, 0, 0) / SECONDS_PER_DAY;
        if(days < length || year >= 2099) break;
        days -= length;
        year++;
    }
    while(month < 12) {
        uint32_t length =
            (netatmo_time(year, month + 1, 1, 0, 0, 0) - netatmo_time(year, month, 1, 0, 0, 0)) /
            SECONDS_PER_DAY;
        if(days < length) break;
        days -= length;
        month++;
    }
    snprintf(
        out,
        size,
        "%04d-%02d-%02u %02u:%02u",
        year,
        month,
        (unsigned)(days + 1),
        (unsigned)(minutes / 60),
        (unsigned)(minutes % 60));
}

void netatmo_time_pretty(uint32_t time, bool year, char* out, size_t size) {
    static const char months[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char text[24]; /* 2026-12-24 08:15 */
    netatmo_time_format(time, text, sizeof(text));
    uint8_t month = (uint8_t)((text[5] - '0') * 10 + text[6] - '1');
    if(year) {
        snprintf(out, size, "%.2s %s %.4s %s", &text[8], months[month % 12], text, &text[11]);
    } else {
        snprintf(out, size, "%.2s %s %s", &text[8], months[month % 12], &text[11]);
    }
}

bool netatmo_record_time(const char* line, uint32_t* time) {
    static const char pattern[] = "0000-00-00 00:00:00,";
    int part[6] = {0};
    uint8_t index = 0;
    for(uint8_t i = 0; pattern[i]; ++i) {
        if(pattern[i] == '0') {
            if(line[i] < '0' || line[i] > '9') return false;
            part[index] = part[index] * 10 + (line[i] - '0');
        } else {
            if(line[i] != pattern[i]) return false;
            index++;
        }
    }
    if(part[0] < 2000 || part[0] > 2099 || part[1] < 1 || part[1] > 12 || part[2] < 1 ||
       part[2] > 31 || part[3] > 23 || part[4] > 59 || part[5] > 59) {
        return false;
    }
    *time = netatmo_time(part[0], part[1], part[2], part[3], part[4], part[5]);
    return true;
}

/* A number with at most one decimal, in tenths, up to the next comma.  Returns the
 * start of the next field, or NULL if this is not a number.  An empty field is
 * fine and leaves *found alone. */
static const char* parse_tenths(const char* text, int32_t* value, bool* found) {
    if(*text == ',') return text + 1;
    bool negative = *text == '-';
    if(negative) text++;
    int32_t result = 0;
    uint8_t digits = 0;
    while(*text >= '0' && *text <= '9' && digits < 7) {
        result = result * 10 + (*text++ - '0');
        digits++;
    }
    if(!digits) return NULL;
    result *= 10;
    if(*text == '.') {
        text++;
        if(*text < '0' || *text > '9') return NULL;
        result += *text++ - '0';
    }
    if(*text != ',') return NULL;
    *value = negative ? -result : result;
    *found = true;
    return text + 1;
}

bool netatmo_record_parse(const char* line, NetatmoRecord* record) {
    memset(record, 0, sizeof(*record));
    if(!netatmo_record_time(line, &record->time)) return false;

    const char* pos = line + 20;
    for(uint8_t i = 0; i < 8; ++i) {
        char c = *pos++;
        uint8_t digit;
        if(c >= '0' && c <= '9') {
            digit = c - '0';
        } else if(c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        record->id = record->id << 4 | digit;
    }
    if(*pos++ != ',') return false;

    const char* end = strchr(pos, ',');
    if(!end) return false;
    record->kind = NetatmoKindOther;
    for(uint8_t kind = 0; kind <= NetatmoKindOther; ++kind) {
        const char* name = netatmo_kind_name((NetatmoKind)kind);
        if(strlen(name) == (size_t)(end - pos) && !strncmp(name, pos, end - pos)) {
            record->kind = (NetatmoKind)kind;
        }
    }
    pos = end + 1;

    /* temperature, humidity, CO2 ppm, CO2 raw, wind */
    static const int8_t order[] = {
        NetatmoMetricTemp, NetatmoMetricHumidity, NetatmoMetricCo2, -1, NetatmoMetricWind};
    for(uint8_t i = 0; i < sizeof(order); ++i) {
        int32_t value = 0;
        bool found = false;
        pos = parse_tenths(pos, &value, &found);
        if(!pos) return false;
        if(!found) continue;
        if(order[i] < 0) {
            record->co2_raw = (uint32_t)(value / 10);
        } else {
            record->value[order[i]] = value;
            record->metrics |= 1 << order[i];
        }
    }

    /* wind direction, battery, link, RSSI */
    for(uint8_t i = 0; i < 4 && pos; ++i) {
        int32_t value = 0;
        bool found = false;
        pos = parse_tenths(pos, &value, &found);
        if(i == 3 && pos && value < 0 && value > -2000) record->rssi = (int16_t)(value / 10);
    }
    return true;
}

void netatmo_record_calibrate(NetatmoRecord* record, const NetatmoCo2Cal* cals, uint8_t count) {
    if(!record->co2_raw) return;
    for(uint8_t i = 0; i < count; ++i) {
        if(cals[i].id != record->id) continue;
        record->value[NetatmoMetricCo2] = netatmo_co2_ppm(&cals[i], record->co2_raw) * 10;
        record->metrics |= 1 << NetatmoMetricCo2;
    }
}

void netatmo_fresh_air_add(NetatmoFreshAir* search, const NetatmoRecord* record) {
    if(record->id != search->id || !record->co2_raw) return;
    uint32_t both = record->co2_raw < search->previous ? record->co2_raw : search->previous;
    if(both > search->raw) search->raw = both;
    search->previous = record->co2_raw;
}

void netatmo_lines_feed(
    NetatmoLines* lines,
    const char* data,
    size_t size,
    NetatmoLineCallback callback,
    void* context) {
    for(size_t i = 0; i < size; ++i) {
        if(data[i] != '\n') {
            if(lines->length < sizeof(lines->line) - 1) lines->line[lines->length++] = data[i];
            continue;
        }
        lines->line[lines->length] = '\0';
        lines->length = 0;
        callback(lines->line, context);
    }
}

/* The files come in any order, so the first time of a value is searched, too. */
static void stats_add(NetatmoStats* stats, int32_t value, uint32_t time) {
    if(!stats->count || value < stats->min || (value == stats->min && time < stats->min_time)) {
        stats->min = value;
        stats->min_time = time;
    }
    if(!stats->count || value > stats->max || (value == stats->max && time < stats->max_time)) {
        stats->max = value;
        stats->max_time = time;
    }
    stats->sum += value;
    stats->count++;
}

static int32_t rounded_average(int64_t sum, uint32_t count) {
    if(!count) return 0;
    int64_t half = count / 2;
    return (int32_t)((sum < 0 ? sum - half : sum + half) / (int64_t)count);
}

int32_t netatmo_tenths_round(int32_t tenths) {
    return (tenths + (tenths < 0 ? -5 : 5)) / 10;
}

int32_t netatmo_tenths_fahrenheit(int32_t celsius) {
    return netatmo_tenths_round(celsius * 18) + 320;
}

int32_t netatmo_stats_average(const NetatmoStats* stats) {
    return rounded_average(stats->sum, stats->count);
}

static bool is_noise(const NetatmoReportModule* module) {
    if(module->records > 1) return false;
    for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
        if(module->stats[i].count) return false;
    }
    return true;
}

static void report_remove(NetatmoReport* report, uint8_t pos) {
    report->count--;
    memmove(
        &report->modules[pos],
        &report->modules[pos + 1],
        (report->count - pos) * sizeof(report->modules[0]));
}

void netatmo_report_finish(NetatmoReport* report) {
    for(uint8_t i = report->count; i > 0; --i) {
        if(is_noise(&report->modules[i - 1])) report_remove(report, i - 1);
    }
}

void netatmo_report_overview(const NetatmoReport* report, NetatmoOverview* overview) {
    memset(overview, 0, sizeof(*overview));
    for(uint8_t i = 0; i < report->count; ++i) {
        const NetatmoReportModule* module = &report->modules[i];
        if(!i || module->first < overview->first) overview->first = module->first;
        if(module->last > overview->last) overview->last = module->last;
        overview->records += module->records;
        if(module->kind == NetatmoKindBase) {
            overview->bases++;
        } else if(module->kind == NetatmoKindOther) {
            overview->unknown++;
        } else {
            overview->modules++;
        }
    }
}

void netatmo_report_add(NetatmoReport* report, const NetatmoRecord* record) {
    uint8_t pos = 0;
    while(pos < report->count && report->modules[pos].id < record->id)
        pos++;
    NetatmoReportModule* module = &report->modules[pos];
    if(pos == report->count || module->id != record->id) {
        if(report->count == NETATMO_REPORT_MAX) {
            /* Noise makes room for a real module. */
            uint8_t noise = 0;
            while(noise < report->count && !is_noise(&report->modules[noise]))
                noise++;
            if(noise == report->count) {
                report->full = true;
                return;
            }
            report_remove(report, noise);
            if(noise < pos) pos--;
            module = &report->modules[pos];
        }
        memmove(module + 1, module, (report->count - pos) * sizeof(*module));
        memset(module, 0, sizeof(*module));
        module->id = record->id;
        module->first = record->time;
        report->count++;
    }
    /* The files come in any order. */
    if(record->time < module->first) module->first = record->time;
    if(record->time >= module->last) {
        module->last = record->time;
        module->kind = record->kind;
    }
    module->records++;
    if(record->rssi &&
       (!module->strongest || record->rssi > module->strongest ||
        (record->rssi == module->strongest && record->time < module->strongest_time))) {
        module->strongest = record->rssi;
        module->strongest_time = record->time;
    }
    for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
        if(record->metrics & (1 << i))
            stats_add(&module->stats[i], record->value[i], record->time);
    }
}

void netatmo_trend_init(NetatmoTrend* trend, uint32_t id, uint32_t start, uint32_t span) {
    memset(trend, 0, sizeof(*trend));
    trend->id = id;
    trend->start = start;
    trend->span = span;
}

void netatmo_trend_add(NetatmoTrend* trend, const NetatmoRecord* record) {
    if(record->id != trend->id || record->time < trend->start) return;
    uint32_t offset = record->time - trend->start;
    if(offset >= trend->span) return;
    uint8_t column = (uint8_t)((uint64_t)offset * NETATMO_TREND_COLUMNS / trend->span);
    for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
        if(!(record->metrics & (1 << i))) continue;
        NetatmoTrendMetric* metric = &trend->metrics[i];
        stats_add(&metric->stats, record->value[i], record->time);
        if(record->time >= metric->last_time) {
            metric->last_time = record->time;
            metric->last = record->value[i];
        }
        if(metric->count[column] == UINT16_MAX) continue;
        metric->sum[column] += record->value[i];
        metric->count[column]++;
    }
}

bool netatmo_trend_column(const NetatmoTrendMetric* metric, uint8_t column, int32_t* value) {
    if(!metric->count[column]) return false;
    *value = rounded_average(metric->sum[column], metric->count[column]);
    return true;
}

uint8_t netatmo_trend_max_gap(const NetatmoTrend* trend) {
    uint32_t gap = (15 * 60 * NETATMO_TREND_COLUMNS + trend->span - 1) / trend->span;
    return gap ? gap : 1;
}
