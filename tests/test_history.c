#include "../netatmo_history.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t reference(int y, int mo, int d, int h, int mi, int s) {
    struct tm tm = {
        .tm_year = y - 1900,
        .tm_mon = mo - 1,
        .tm_mday = d,
        .tm_hour = h,
        .tm_min = mi,
        .tm_sec = s};
    return (uint32_t)(timegm(&tm) - 946684800);
}

static void add_to_report(const char* line, void* context) {
    NetatmoRecord record;
    if(netatmo_record_parse(line, &record)) netatmo_report_add(context, &record);
}

/* With a file name: print its report, to compare with another program. */
static int report_file(const char* path) {
    FILE* file = fopen(path, "rb");
    if(!file) return 1;
    static NetatmoReport report;
    NetatmoLines lines = {0};
    char chunk[777];
    size_t size;
    while((size = fread(chunk, 1, sizeof(chunk), file)) > 0)
        netatmo_lines_feed(&lines, chunk, size, add_to_report, &report);
    fclose(file);
    netatmo_report_finish(&report);
    for(uint8_t i = 0; i < report.count; ++i) {
        const NetatmoReportModule* m = &report.modules[i];
        char first[20], last[20];
        netatmo_time_format(m->first, first, sizeof(first));
        netatmo_time_format(m->last, last, sizeof(last));
        printf(
            "%08lX %u %s %s %ddBm",
            (unsigned long)m->id,
            (unsigned)m->records,
            first,
            last,
            m->strongest);
        for(uint8_t k = 0; k < NetatmoMetricCount; ++k)
            printf(
                " %d/%d/%d",
                (int)m->stats[k].min,
                (int)netatmo_stats_average(&m->stats[k]),
                (int)m->stats[k].max);
        printf("\n");
    }
    return 0;
}

int main(int argc, char** argv) {
    if(argc > 1) return report_file(argv[1]);
    char text[24];

    /* Every day of the century, against the C library */
    for(int y = 2000; y < 2100; ++y) {
        for(int mo = 1; mo <= 12; ++mo) {
            int days = mo == 2                                     ? (y % 4 ? 28 : 29) :
                       (mo == 4 || mo == 6 || mo == 9 || mo == 11) ? 30 :
                                                                     31;
            for(int d = 1; d <= days; ++d) {
                uint32_t time = netatmo_time(y, mo, d, 23, 59, 58);
                assert(time == reference(y, mo, d, 23, 59, 58));
                char expected[24];
                snprintf(expected, sizeof(expected), "%04d-%02d-%02d 23:59", y, mo, d);
                netatmo_time_format(time, text, sizeof(text));
                assert(!strcmp(text, expected));
            }
        }
    }
    assert(netatmo_time(2000, 1, 1, 0, 0, 0) == 0);

    NetatmoRecord r;
    assert(netatmo_record_parse(
        "2026-12-24 00:01:41,01123403,Indoor,-0.4,60,1148,152759,,,5522,-76,-93,", &r));
    assert(r.id == 0x01123403 && r.kind == NetatmoKindIndoor && r.co2_raw == 152759);
    assert(r.time == netatmo_time(2026, 12, 24, 0, 1, 41));
    assert(
        r.metrics ==
        (1 << NetatmoMetricTemp | 1 << NetatmoMetricHumidity | 1 << NetatmoMetricCo2));
    assert(r.value[NetatmoMetricTemp] == -4 && r.value[NetatmoMetricHumidity] == 600);
    assert(r.value[NetatmoMetricCo2] == 11480);
    assert(r.rssi == -93);
    assert(netatmo_record_parse("2026-12-24 00:01:41,01123405,Wind,,,,,12.3,270,5522,,-93,", &r));
    assert(r.kind == NetatmoKindWind && r.metrics == 1 << NetatmoMetricWind);
    assert(r.value[NetatmoMetricWind] == 123 && r.co2_raw == 0);

    /* What the app writes can be read back. */
    NetatmoReading reading = {
        .id = 0x01123402,
        .kind = NetatmoKindOutdoor,
        .temp_c = -12.3f,
        .humidity = 100,
        .battery_mv = 5300,
        .fields = NetatmoFieldTemp | NetatmoFieldHumidity | NetatmoFieldBattery};
    char row[256];
    assert(netatmo_csv_row(&reading, "2028-02-29 12:00:00", 0, -70, row, sizeof(row)));
    assert(netatmo_record_parse(row, &r) && r.kind == NetatmoKindOutdoor && r.metrics == 5);
    assert(r.value[NetatmoMetricTemp] == -123 && r.value[NetatmoMetricHumidity] == 1000);
    assert(netatmo_record_parse("2028-02-29 12:00:00,0012347E,Base,,,,,,,,,-61,02 03", &r));
    assert(r.kind == NetatmoKindBase && !r.metrics && !r.co2_raw && r.rssi == -61);

    const char* bad[] = {
        "",
        NETATMO_CSV_HEADER,
        "2026-12-24 00:01:41",
        "2026-12-24 00:01:41,",
        "2026-12-24 00:01:41,0112",
        "2026-12-24 00:01:41,01123403,Indoor",
        "2026-12-24 00:01:41,01123403,Indoor,19.0,5",
        "2026-13-24 00:01:41,01123403,Indoor,19.0,50,,,,,",
        "26-12-24 00:01:41,01123403,Indoor,1,2,,,,,",
        "2026-12-24 00:01:41,0112340G,Indoor,19.0,50,,,,,",
        "2026-12-24 00:01:41,01123403,Indoor,x,50,,,,,",
        "2026-12-24 00:01:41,01123403,Indoor,-,50,,,,,",
        "2026-12-24 00:01:41,01123403,Indoor,1.,50,,,,,",
        "2026-12-24 00:01:41,01123403,Indoor,99999999999,50,,,,,"};
    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        assert(!netatmo_record_parse(bad[i], &r));

    /* The current calibration wins; without one, the saved ppm stays. */
    NetatmoCo2Cal cal = {.id = 0x01123403, .raw = 150000, .ppm = 800};
    netatmo_record_parse("2026-12-24 00:01:41,01123403,Indoor,1.0,60,1148,150000,,,1,,1,", &r);
    netatmo_record_calibrate(&r, &cal, 1);
    assert(r.value[NetatmoMetricCo2] == 8000);
    netatmo_record_parse("2026-12-24 00:01:41,01123404,Indoor,1.0,60,1148,150000,,,1,,1,", &r);
    netatmo_record_calibrate(&r, &cal, 1);
    assert(r.value[NetatmoMetricCo2] == 11480);
    netatmo_record_parse("2026-12-24 00:01:41,01123403,Indoor,1.0,60,,150000,,,1,,1,", &r);
    assert(!(r.metrics & 1 << NetatmoMetricCo2));
    netatmo_record_calibrate(&r, &cal, 1);
    assert(r.metrics & 1 << NetatmoMetricCo2);

    /* Report: files in any order, pieces of any size, a long line */
    const char* csv = NETATMO_CSV_HEADER
        "2026-12-24 10:00:00,01123403,Indoor,20.0,60,,,,,1,,-93,\n"
        "2026-12-24 11:00:00,01123403,Indoor,21.0,50,,,,,1,-70,-58,\n"
        "2026-12-24 11:00:00,00112340,Other,,,,,,,,,-60,"
        "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF0011223344556677889900\n"
        "2026-12-23 09:00:00,01123403,Indoor,-1.0,40,900,,,,1,,1,\n"
        "2026-12-24 12:00:00,01123403,Ind";
    for(size_t step = 1; step < 130; ++step) {
        static NetatmoReport report;
        memset(&report, 0, sizeof(report));
        NetatmoLines lines = {0};
        for(size_t i = 0; i < strlen(csv); i += step) {
            size_t left = strlen(csv) - i;
            netatmo_lines_feed(&lines, csv + i, left < step ? left : step, add_to_report, &report);
        }
        assert(report.count == 2 && !report.full);
        assert(report.modules[0].strongest == -60 && report.modules[1].strongest == -58);
        assert(report.modules[0].id == 0x00112340 && report.modules[0].records == 1);
        const NetatmoReportModule* m = &report.modules[1];
        assert(m->records == 3 && m->kind == NetatmoKindIndoor);
        assert(m->first == netatmo_time(2026, 12, 23, 9, 0, 0));
        assert(m->last == netatmo_time(2026, 12, 24, 11, 0, 0));
        const NetatmoStats* t = &m->stats[NetatmoMetricTemp];
        assert(t->min == -10 && t->max == 210 && netatmo_stats_average(t) == 133);
        assert(t->max_time == netatmo_time(2026, 12, 24, 11, 0, 0) && t->min_time == m->first);
        assert(m->strongest_time == netatmo_time(2026, 12, 24, 11, 0, 0));
        NetatmoOverview all;
        netatmo_report_overview(&report, &all);
        assert(all.modules == 1 && all.unknown == 1 && !all.bases);
        assert(all.first == m->first && all.last == m->last && all.records == m->records + 1);
        assert(m->stats[NetatmoMetricCo2].count == 1 && m->stats[NetatmoMetricWind].count == 0);
        assert(netatmo_stats_average(&m->stats[NetatmoMetricWind]) == 0);
    }
    static NetatmoReport many;
    for(uint32_t i = 0; i < 100; ++i) {
        r.id = i * 7919 % 100;
        netatmo_report_add(&many, &r);
    }
    assert(many.count == NETATMO_REPORT_MAX && many.full);
    for(uint8_t i = 1; i < many.count; ++i)
        assert(many.modules[i - 1].id < many.modules[i].id);

    /* A lot of noise does not push out real modules, and is gone at the end. */
    memset(&many, 0, sizeof(many));
    for(uint32_t i = 0; i < 2000; ++i) {
        memset(&r, 0, sizeof(r));
        r.id = i * 2654435761u;
        r.kind = NetatmoKindOther;
        if(i % 100 == 99) {
            r.id = 0x01000000 + i / 100 % 10;
            r.kind = NetatmoKindOutdoor;
            r.metrics = 1 << NetatmoMetricTemp;
        } else if(i % 2) {
            r.kind = NetatmoKindIndoor; /* as seen once, without values */
        }
        netatmo_report_add(&many, &r);
        for(uint8_t k = 1; k < many.count; ++k)
            assert(many.modules[k - 1].id < many.modules[k].id);
    }
    netatmo_report_finish(&many);
    assert(many.count == 10 && !many.full);
    for(uint8_t i = 0; i < 10; ++i)
        assert(many.modules[i].id == 0x01000000u + i && many.modules[i].records == 2);

    /* Fahrenheit as on the other screens, and whole numbers without "-0" */
    for(int32_t tenths = -600; tenths <= 900; ++tenths) {
        char expected[16], text[16];
        snprintf(expected, sizeof(expected), "%.1f", (double)netatmo_fahrenheit(tenths * 0.1f));
        int32_t f = netatmo_tenths_fahrenheit(tenths);
        snprintf(
            text, sizeof(text), "%s%d.%d", f < 0 ? "-" : "", abs((int)f) / 10, abs((int)f) % 10);
        assert(!strcmp(text, expected));
    }
    assert(netatmo_tenths_round(-4) == 0 && netatmo_tenths_round(-5) == -1);
    assert(netatmo_tenths_round(4) == 0 && netatmo_tenths_round(125) == 13);

    /* Lowest CO2 level: one odd value does not count, also as the first or last one,
     * and other modules and readings without CO2 do not matter. */
    static const uint32_t raws[] = {190000, 146000, 0, 147000, 180000, 0, 146500, 149000, 148500};
    NetatmoFreshAir air = {.id = 7};
    memset(&r, 0, sizeof(r));
    for(uint8_t i = 0; i < sizeof(raws) / sizeof(raws[0]); ++i) {
        r.id = 7;
        r.co2_raw = raws[i];
        netatmo_fresh_air_add(&air, &r);
        assert(i > 0 || !air.raw);
        r.id = 8;
        r.co2_raw = 170000;
        netatmo_fresh_air_add(&air, &r);
    }
    assert(air.raw == 148500);
    r.id = 7;
    r.co2_raw = 199000;
    netatmo_fresh_air_add(&air, &r);
    assert(air.raw == 148500); /* the last one alone */

    /* The first time of a value, whatever the order */
    {
        static NetatmoReport report;
        memset(&r, 0, sizeof(r));
        r.id = 5;
        r.metrics = 1 << NetatmoMetricTemp;
        static const uint32_t order[] = {300, 100, 200};
        for(uint8_t i = 0; i < 3; ++i) {
            r.time = order[i];
            r.rssi = -50;
            netatmo_report_add(&report, &r);
        }
        const NetatmoStats* t = &report.modules[0].stats[NetatmoMetricTemp];
        assert(t->min_time == 100 && t->max_time == 100);
        assert(report.modules[0].strongest_time == 100);
        char pretty[24];
        netatmo_time_pretty(netatmo_time(2028, 2, 29, 8, 5, 59), false, pretty, sizeof(pretty));
        assert(!strcmp(pretty, "29 Feb 08:05"));
        netatmo_time_pretty(netatmo_time(2026, 12, 1, 23, 59, 0), true, pretty, sizeof(pretty));
        assert(!strcmp(pretty, "01 Dec 2026 23:59"));
    }

    /* Trend */
    static NetatmoTrend trend;
    netatmo_trend_init(&trend, 7, 1000, 3600);
    memset(&r, 0, sizeof(r));
    r.id = 7;
    r.metrics = 1 << NetatmoMetricTemp;
    int32_t value;
    const uint32_t times[] = {999, 1000, 1001, 4599, 4600};
    for(uint8_t i = 0; i < 5; ++i) {
        r.time = times[i];
        r.value[NetatmoMetricTemp] = -10 * (i + 1);
        netatmo_trend_add(&trend, &r);
    }
    r.id = 8;
    r.time = 2000;
    netatmo_trend_add(&trend, &r);
    const NetatmoTrendMetric* t = &trend.metrics[NetatmoMetricTemp];
    assert(t->stats.count == 3 && t->stats.min == -40 && t->stats.max == -20 && t->last == -40);
    assert(netatmo_trend_column(t, 0, &value) && value == -25);
    assert(netatmo_trend_column(t, NETATMO_TREND_COLUMNS - 1, &value) && value == -40);
    assert(!netatmo_trend_column(t, 1, &value));
    assert(netatmo_trend_max_gap(&trend) == 23);
    trend.span = 24 * 3600;
    assert(netatmo_trend_max_gap(&trend) == 1);

    printf("All history tests passed.\n");
    return 0;
}
