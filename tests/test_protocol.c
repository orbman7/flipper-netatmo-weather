#include "../netatmo_protocol.h"

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Example frames documented in rtl_433's netatmo_thw.c. */
static const uint8_t outdoor[] = {0x19, 0x01, 0x5a, 0x91, 0x02, 0x7d, 0xad, 0x57, 0x0d, 0x00,
                                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x35, 0x00, 0x00,
                                  0x00, 0x00, 0x76, 0x00, 0x01, 0x58, 0x69, 0x3c};
static const uint8_t status[] = {0x06, 0x01, 0x5a, 0x91, 0x02, 0x7d, 0xad, 0xe5, 0x2a};
static const uint8_t wind[] = {0x31, 0x01, 0x5a, 0x91, 0x03, 0x00, 0xbf, 0x16, 0x18, 0x00, 0x00,
                               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00, 0x00,
                               0x00, 0x00, 0x02, 0x29, 0x00, 0xe4, 0xff, 0xd2, 0xff, 0xf0, 0xff,
                               0x11, 0x8e, 0x1f, 0x2a, 0x00, 0x8e, 0x1f, 0x2a, 0x00, 0x67, 0xae,
                               0x29, 0x00, 0xc4, 0xaf, 0x29, 0x00, 0xa1, 0x52};
static const uint8_t base[] = {0x08, 0x00, 0x5a, 0x90, 0x7e, 0x02, 0xb0, 0x03, 0xb1, 0x80, 0x03};

/* Off-air bits as posted in rtl_433 issue 3649 (not byte aligned there). */
static const uint8_t variant1[] =
    {0x47, 0x25, 0x83, 0x00, 0xff, 0x48, 0x81, 0x3e, 0xc4, 0x6b, 0x8a};
static const uint8_t variant2[] =
    {0x47, 0x25, 0x83, 0x00, 0xff, 0x48, 0x81, 0x3e, 0xd7, 0xeb, 0xe3};

typedef struct {
    int count;
    NetatmoReading last;
    NetatmoReading first;
} Sink;

static void on_frame(const NetatmoReading* reading, void* context) {
    Sink* sink = context;
    if(sink->count++ == 0) sink->first = *reading;
    sink->last = *reading;
}

typedef struct {
    uint8_t data[512];
    size_t bits;
} Bits;

static void put(Bits* b, const uint8_t* src, size_t nbits) {
    for(size_t i = 0; i < nbits; ++i, ++b->bits) {
        if((src[i / 8] >> (7 - i % 8)) & 1) b->data[b->bits / 8] |= 0x80 >> (b->bits % 8);
    }
}

static void put_frame(Bits* b, uint16_t sync, const uint8_t* frame, size_t size) {
    static const uint8_t preamble[4] = {0xaa, 0xaa, 0xaa, 0xaa};
    uint8_t s[2] = {(uint8_t)(sync >> 8), (uint8_t)sync};
    put(b, preamble, 32);
    put(b, s, 16);
    put(b, frame, size * 8);
}

static Sink run(const Bits* b, size_t chunk) {
    Sink sink = {0};
    NetatmoStream stream;
    netatmo_stream_reset(&stream);
    size_t total = b->bits / 8 + 1;
    for(size_t pos = 0; pos < total; pos += chunk) {
        size_t n = total - pos < chunk ? total - pos : chunk;
        netatmo_stream_feed(&stream, b->data + pos, n, on_frame, &sink);
    }
    return sink;
}

static uint32_t rng = 0x12345678;
static uint8_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return (uint8_t)(rng >> 11);
}

/* Reference values computed as rtl_433 does, over many wind vectors. */
static void test_wind_math(void) {
    uint8_t f[sizeof(wind)];
    for(int a = -700; a <= 700; a += 37) {
        for(int c = -700; c <= 700; c += 41) {
            memcpy(f, wind, sizeof(f));
            memset(&f[25], 0, 8);
            f[25] = (uint8_t)a;
            f[26] = (uint8_t)(a >> 8);
            f[29] = (uint8_t)c;
            f[30] = (uint8_t)(c >> 8);
            uint16_t crc = netatmo_crc16(f, 50);
            f[50] = (uint8_t)(crc >> 8);
            f[51] = (uint8_t)crc;
            NetatmoReading r;
            assert(netatmo_decode_frame(f, sizeof(f), &r));
            double speed = sqrt((double)a * a + (double)c * c) * 0.05;
            int dir = (int)(atan2(c, a) / 3.14159265358979 * 180 + 315) % 360;
            int diff = abs(dir - r.wind_dir_deg);
            assert(fabs(speed - (double)r.wind_kmh) < 0.01);
            assert(diff <= 1 || diff == 359);
        }
    }
}

/* Decode a copy of a frame with one 16-bit value changed and a valid CRC. */
static bool decode_with(const uint8_t* frame, size_t size, size_t at, int value, bool wide) {
    uint8_t f[NETATMO_FRAME_MAX];
    NetatmoReading r;
    memcpy(f, frame, size);
    f[at] = (uint8_t)value;
    if(wide) f[at + 1] = (uint8_t)(value >> 8);
    uint16_t crc = netatmo_crc16(f, size - 2);
    f[size - 2] = (uint8_t)(crc >> 8);
    f[size - 1] = (uint8_t)crc;
    return netatmo_decode_frame(f, size, &r);
}

/* Frames with a valid CRC but impossible values are noise. */
static void test_impossible_values(const uint8_t* co2, size_t co2_size) {
    const size_t n = sizeof(outdoor);
    /* Battery: 2 mV units below 3500, else 1 mV.  49184 was really received. */
    assert(!decode_with(outdoor, n, 7, 49184, true));
    assert(!decode_with(outdoor, n, 7, 0, true));
    assert(!decode_with(outdoor, n, 7, 1249, true) && decode_with(outdoor, n, 7, 1250, true));
    assert(decode_with(outdoor, n, 7, 3499, true) && decode_with(outdoor, n, 7, 3500, true));
    assert(decode_with(outdoor, n, 7, 8000, true) && !decode_with(outdoor, n, 7, 8001, true));
    assert(
        !decode_with(co2, co2_size, 7, 2499, true) && decode_with(co2, co2_size, 7, 2500, true));
    assert(!decode_with(co2, co2_size, 7, 49184, true));
    assert(!decode_with(wind, sizeof(wind), 7, 49184, true));
    /* Temperature -60..90 C, humidity up to 100 %, wind below 400 km/h. */
    assert(decode_with(outdoor, n, 22, -600, true) && !decode_with(outdoor, n, 22, -601, true));
    assert(decode_with(outdoor, n, 22, 900, true) && !decode_with(outdoor, n, 22, 901, true));
    assert(decode_with(outdoor, n, 25, 100, false) && !decode_with(outdoor, n, 25, 101, false));
    assert(!decode_with(wind, sizeof(wind), 25, 20000, true));
    /* Link level, also in status frames; "nothing heard" stays valid. */
    assert(!decode_with(outdoor, n, 6, 28, false));
    assert(!decode_with(status, sizeof(status), 6, 28, false));
    assert(decode_with(status, sizeof(status), 6, NETATMO_NO_SIGNAL, false));
}

static void test_fahrenheit(void) {
    assert(fabsf(netatmo_fahrenheit(0.0f) - 32.0f) < 0.01f);
    assert(fabsf(netatmo_fahrenheit(-40.0f) + 40.0f) < 0.01f);
    assert(fabsf(netatmo_fahrenheit(90.0f) - 194.0f) < 0.01f);
    char text[8];
    snprintf(text, sizeof(text), "%.1f", (double)netatmo_fahrenheit(-17.8f));
    assert(strcmp(text, "0.0") == 0); /* not "-0.0" */
}

int main(void) {
    NetatmoReading r;

    test_fahrenheit();

    assert(netatmo_decode_frame(outdoor, sizeof(outdoor), &r));
    assert(r.kind == NetatmoKindOutdoor && r.id == 0x015a9102);
    assert(fabsf(r.temp_c - 11.8f) < 0.01f && r.humidity == 88);
    assert(r.battery_mv == 6830 && r.link_db == -83 && r.firmware == 53);

    /* Negative temperature: -5.3 C = 0xFFCB. */
    uint8_t cold[sizeof(outdoor)];
    memcpy(cold, outdoor, sizeof(cold));
    cold[22] = 0xcb;
    cold[23] = 0xff;
    uint16_t crc = netatmo_crc16(cold, 26);
    cold[26] = (uint8_t)(crc >> 8);
    cold[27] = (uint8_t)crc;
    assert(netatmo_decode_frame(cold, sizeof(cold), &r));
    assert(fabsf(r.temp_c + 5.3f) < 0.01f);

    /* Indoor module received by the app (ID altered, CRC recomputed): same
     * layout, battery in 1 mV units.  Values confirmed by the owner. */
    uint8_t indoor[28] = {0x19, 0x01, 0x12, 0x34, 0x03, 0x7d, 0xb7, 0xa2, 0x15};
    indoor[17] = 0x35;
    indoor[22] = 0xce;
    indoor[24] = 0x01;
    indoor[25] = 0x38;
    crc = netatmo_crc16(indoor, 26);
    indoor[26] = (uint8_t)(crc >> 8);
    indoor[27] = (uint8_t)crc;
    assert(netatmo_decode_frame(indoor, sizeof(indoor), &r));
    assert(r.kind == NetatmoKindIndoor && r.battery_mv == 5538);
    assert(fabsf(r.temp_c - 20.6f) < 0.01f && r.humidity == 56);

    /* Rare indoor frame with CO2, received by the app (ID altered). */
    uint8_t co2[33] = {0x1e, 0x01, 0x12, 0x34, 0x04, 0x7d, 0xba, 0xdf, 0x13};
    co2[17] = 0x35;
    co2[22] = 0xbe;
    co2[24] = 0x01;
    co2[25] = 0x35;
    co2[26] = 0x0e;
    co2[27] = 0x41;
    co2[28] = 0x3b;
    co2[29] = 0x02;
    crc = netatmo_crc16(co2, 31);
    co2[31] = (uint8_t)(crc >> 8);
    co2[32] = (uint8_t)crc;
    assert(netatmo_decode_frame(co2, sizeof(co2), &r));
    assert(r.kind == NetatmoKindIndoor && (r.fields & NetatmoFieldCo2) && r.co2_raw == 146241);
    assert(fabsf(r.temp_c - 19.0f) < 0.01f && r.humidity == 53 && r.battery_mv == 5087);

    test_impossible_values(co2, sizeof(co2));

    /* Raw CO2 signal against what the Netatmo app showed for that moment.
     * The last 10 were received after the formula had been fitted. */
    static const struct {
        int module;
        uint32_t raw;
        int ppm;
    } co2_ref[] = {
        {0, 155660, 715},  {0, 156162, 679},  {0, 156190, 700},  {0, 156424, 658},
        {0, 157739, 515},  {0, 157821, 515},  {0, 153550, 1040}, {0, 153791, 1022},
        {0, 154106, 1001}, {1, 145736, 828},  {1, 146241, 785},  {1, 146546, 746},
        {1, 146705, 724},  {1, 148557, 519},  {1, 148715, 502},  {1, 148477, 506},
        {1, 148476, 507},  {1, 147903, 541},  {1, 147902, 561},  {1, 147998, 571},
        {1, 147663, 589},  {0, 152130, 1249}, {0, 151969, 1257}, {0, 152209, 1260},
        {0, 151969, 1265}, {0, 149755, 1527}, {0, 150389, 1556}, {0, 150309, 1537},
        {1, 145429, 874},  {1, 144488, 977},  {1, 144073, 1038}, {1, 144005, 1063},
        {0, 149522, 1577}, {0, 149123, 1748}, {0, 149108, 1752}, {0, 149363, 1740},
        {0, 149520, 1717}, {1, 139445, 1724}, {1, 139365, 1778}, {1, 139046, 1820},
        {1, 138726, 1872}, {1, 138647, 1889},
    };
    NetatmoCo2Cal cals[2] = {{0, 154000, 977, 0, 0}, {1, 147000, 675, 0, 0}};
    /* Like a fresh air calibration: only the lowest reading of each module. */
    NetatmoCo2Cal fresh[2] = {{0, 157821, 515, 0, 0}, {1, 148715, 502, 0, 0}};
    for(size_t i = 0; i < sizeof(co2_ref) / sizeof(co2_ref[0]); ++i) {
        int module = co2_ref[i].module;
        assert(abs((int)netatmo_co2_ppm(&cals[module], co2_ref[i].raw) - co2_ref[i].ppm) <= 80);
        assert(abs((int)netatmo_co2_ppm(&fresh[module], co2_ref[i].raw) - co2_ref[i].ppm) <= 95);
    }
    for(int delta = -9000; delta <= 25000; delta += 500) {
        double exact = 2977.0 * exp(delta * 451e-7) - 2000.0;
        double got = netatmo_co2_ppm(&cals[0], (uint32_t)(154000 - delta));
        assert(exact < 300 || exact > 5000 || fabs(got - exact) <= 1.0);
    }
    assert(netatmo_co2_ppm(&cals[0], 0) == 5000);
    assert(netatmo_co2_ppm(&cals[0], 0xffffffff) == 300);

    /* Below fresh air: only until that signal is the new calibration. */
    NetatmoCo2Cal low = {0, 157000, 420, 0, 0};
    assert(!netatmo_co2_below_fresh_air(&low, 157000));
    assert(!netatmo_co2_below_fresh_air(&low, 156000));
    assert(netatmo_co2_below_fresh_air(&low, 157100));
    assert(netatmo_co2_below_fresh_air(&low, 157000 + 23500)); /* was set at 5000 ppm */
    assert(!netatmo_co2_below_fresh_air(&low, 0));
    assert(!netatmo_co2_below_fresh_air(&low, 0xffffffff));
    for(uint32_t raw = 100000; raw < 200000; raw += 7) {
        low.raw = raw;
        assert(!netatmo_co2_below_fresh_air(&low, raw));
    }

    /* Calibration file: bad or short lines must not swallow the next one. */
    NetatmoCo2Cal parsed[3];
    const char* text = "01123403 155716 736 1706\r\n\n# note\n01123404 147083\n"
                       "01123405 1 99999\n01123406 5 420";
    assert(netatmo_co2_cal_parse(text, parsed, 3) == 2);
    assert(parsed[0].id == 0x01123403 && parsed[0].raw == 155716 && parsed[0].ppm == 736);
    assert(parsed[1].id == 0x01123406 && parsed[1].ppm == 420);
    assert(parsed[0].date == 0 && parsed[1].date == 0); /* 1706 is an old rate */
    assert(netatmo_co2_cal_parse(text, parsed, 1) == 1);
    text = "01123403 155716 736 2026-12-24\n01123404 1 420 2026-13-24\n01123405 1 420 2026-12";
    assert(netatmo_co2_cal_parse(text, parsed, 3) == 3);
    assert(parsed[0].date == 20261224 && parsed[1].date == 0 && parsed[2].date == 0);
    assert(parsed[0].checked == 0);
    text = "01123403 4294967295 5000 2026-12-16 2026-12-24\r\n01123404 1 420 2026-12-16 x\n"
           "01123405 1 420 x 2026-12-24";
    assert(netatmo_co2_cal_parse(text, parsed, 3) == 3);
    assert(parsed[0].date == 20261216 && parsed[0].checked == 20261224);
    assert(parsed[1].date == 20261216 && parsed[1].checked == 0);
    assert(parsed[2].date == 0 && parsed[2].checked == 0);
    assert(netatmo_co2_cal_parse("", parsed, 3) == 0);

    /* CSV lines: always 13 columns, empty where the frame has no value. */
    char row[256];
    assert(netatmo_decode_frame(co2, sizeof(co2), &r));
    assert(netatmo_csv_row(&r, "2026-12-23 17:45:02", 785, -84, row, sizeof(row)));
    assert(
        !strcmp(row, "2026-12-23 17:45:02,01123404,Indoor,19.0,53,785,146241,,,5087,-70,-84,\n"));
    assert(netatmo_csv_date("2026-12-24.csv") == 20261224);

    /* CO2 samples to compare with an entered value; the clock may wrap around */
    {
        const uint32_t minute = 60000;
        uint32_t now = 3 * minute;
        NetatmoCo2Sample samples[4] = {
            {now - 2 * minute, 150000},
            {now - 7 * minute, 150301},
            {now - 12 * minute, 170000},
            {0, 0}};
        NetatmoCo2Match match;
        assert(netatmo_co2_match(samples, 4, now, &match) && match.raw == 150151);
        assert(match.lowest == 150000 && match.highest == 150301);
        now += 10 * minute; /* only older ones: the newest */
        assert(netatmo_co2_match(samples, 4, now, &match) && match.raw == 150000);
        assert(match.lowest == 150000 && match.highest == 150000);
        now += 9 * minute;
        assert(!netatmo_co2_match(samples, 4, now, &match));
        assert(!netatmo_co2_match(samples + 3, 1, 5, &match));
    }
    const char* other[] = {
        "",
        "co2.txt",
        "2026-12-24.csv.bak",
        "2026-12-24.txt",
        "a2026-12-24.csv",
        "2026-13-24.csv",
        "2026-12-00.csv",
        "2026-1-024.csv",
        " 026-12-24.csv",
        "1999-12-24.csv",
        "2026_12_24.csv",
        "2026-12-24"};
    for(size_t i = 0; i < sizeof(other) / sizeof(other[0]); ++i)
        assert(netatmo_csv_date(other[i]) == 0);
    assert(netatmo_decode_frame(cold, sizeof(cold), &r));
    assert(netatmo_csv_row(&r, "t", 0, -90, row, sizeof(row)));
    assert(!strcmp(row, "t,015A9102,Outdoor,-5.3,88,,,,,6830,-83,-90,\n"));
    assert(netatmo_decode_frame(wind, sizeof(wind), &r));
    assert(netatmo_csv_row(&r, "t", 0, -90, row, sizeof(row)));
    assert(!strcmp(row, "t,015A9103,Wind,,,,,3.2,236,6166,-65,-90,\n"));
    assert(!netatmo_csv_row(&r, "t", 0, -90, row, 20));
    assert(netatmo_decode_frame(base, sizeof(base), &r));
    assert(netatmo_csv_row(&r, "t", 0, -61, row, sizeof(row)));
    assert(!strcmp(row, "t,005A907E,Base,,,,,,,,,-61,02 03\n"));
    uint8_t longest[NETATMO_FRAME_MAX] = {NETATMO_LEN_MAX, 0x01};
    crc = netatmo_crc16(longest, NETATMO_LEN_MAX + 1);
    longest[NETATMO_LEN_MAX + 1] = (uint8_t)(crc >> 8);
    longest[NETATMO_LEN_MAX + 2] = (uint8_t)crc;
    assert(netatmo_decode_frame(longest, sizeof(longest), &r) && r.kind == NetatmoKindOther);
    assert(netatmo_csv_row(&r, "2026-12-23 17:45:02", 0, -100, row, sizeof(row)));
    assert(strstr(row, ",,,,,,,,,-100,3D01") && strlen(row) > 150);

    /* A zero bit lost in either long run is put back. */
    for(size_t lost = 75; lost < 170; lost += 5) {
        bool in_run = lost < 138 || lost > 144;
        Bits slip = {0};
        put_frame(&slip, 0xe9c8, status, sizeof(status));
        static const uint8_t lead[6] = {0xaa, 0xaa, 0xaa, 0xaa, 0xe9, 0xc8};
        put(&slip, lead, 48);
        for(size_t bit = 0; bit < sizeof(co2) * 8; ++bit) {
            if(bit == lost) continue;
            uint8_t value = (uint8_t)(co2[bit / 8] << (bit % 8));
            put(&slip, &value, 1);
        }
        static const uint8_t after[2] = {0x9b, 0x53};
        put(&slip, after, 16);
        Sink repaired = run(&slip, 38);
        if(in_run) assert(repaired.count == 2 && repaired.last.co2_raw == 146241);
    }

    /* The same after the radio was restarted in the middle of a frame */
    {
        NetatmoStream restarted;
        netatmo_stream_reset(&restarted);
        restarted.learned_sync = 0xe9c8;
        restarted.active = 5;
        restarted.history = 0xaaaa;
        netatmo_stream_restart(&restarted);
        assert(restarted.learned_sync == 0xe9c8 && !restarted.active && !restarted.history);
    }

    /* An indoor module with nearly empty batteries */
    r = (NetatmoReading){.kind = NetatmoKindOutdoor, .battery_mv = 6800};
    netatmo_as_indoor(&r);
    assert(r.kind == NetatmoKindIndoor && r.battery_mv == 3400);
    netatmo_as_indoor(&r);
    assert(r.kind == NetatmoKindIndoor && r.battery_mv == 3400);

    assert(netatmo_decode_frame(status, sizeof(status), &r));
    assert(r.kind == NetatmoKindModule && r.id == 0x015a9102 && r.link_db == -83);

    /* rtl_433 reports 3.167 km/h from 236 degrees for this frame. */
    assert(netatmo_decode_frame(wind, sizeof(wind), &r));
    assert(r.kind == NetatmoKindWind && r.battery_mv == 6166 && r.firmware == 27);
    assert(fabsf(r.wind_kmh - 3.167f) < 0.001f && r.wind_dir_deg == 236);
    test_wind_math();

    assert(netatmo_decode_frame(base, sizeof(base), &r));
    assert(r.kind == NetatmoKindBase && r.link_count == 2);
    assert(r.links[0].module == 2 && r.links[0].value == 0xb0);
    assert(r.links[1].module == 3 && r.links[1].value == 0xb1);

    /* Any single bit error must be rejected; so must truncated frames. */
    for(size_t bit = 0; bit < sizeof(outdoor) * 8; ++bit) {
        uint8_t broken[NETATMO_FRAME_MAX] = {0};
        memcpy(broken, outdoor, sizeof(outdoor));
        broken[bit / 8] ^= 0x80 >> (bit % 8);
        assert(!netatmo_decode_frame(broken, sizeof(broken), &r));
    }
    assert(!netatmo_decode_frame(outdoor, sizeof(outdoor) - 1, &r));

    /* Every bit alignment, several read sizes, known and unknown sync words,
     * and two frames following each other closely (request, then reply). */
    static const uint16_t syncs[] = {0xe712, 0x8e4b, 0xd391};
    static const uint8_t gap[3] = {0x3c, 0x91, 0x5e};
    for(size_t offset = 0; offset < 8; ++offset) {
        for(size_t s = 0; s < 3; ++s) {
            for(size_t chunk = 1; chunk <= 63; chunk += 31) {
                Bits b = {0};
                put(&b, gap, 8 + offset);
                put_frame(&b, syncs[s], base, sizeof(base));
                put(&b, gap, 11);
                put_frame(&b, syncs[s], wind, sizeof(wind));
                Sink sink = run(&b, chunk);
                assert(sink.count == 2);
                assert(sink.first.kind == NetatmoKindBase && sink.first.sync == syncs[s]);
                assert(sink.last.kind == NetatmoKindWind && sink.last.wind_dir_deg == 236);
            }
        }
    }

    /* Real received bits of the 0x8E4B station. */
    const uint8_t* variants[] = {variant1, variant2};
    const int8_t links[] = {-120, -81};
    for(int i = 0; i < 2; ++i) {
        static const uint8_t preamble[4] = {0xaa, 0xaa, 0xaa, 0xaa};
        Bits b = {0};
        put(&b, preamble, 31);
        put(&b, variants[i], 88);
        Sink sink = run(&b, 16);
        assert(sink.count == 1);
        assert(sink.last.id == 0x01fe9102 && sink.last.sync == 0x8e4b);
        assert(sink.last.kind == NetatmoKindModule && sink.last.link_db == links[i]);
    }

    /* Request of a base with three modules, received by the app itself
     * (sync word 0xE9C8; IDs altered, CRC recomputed). */
    static const uint8_t base3[] = {
        0x0a, 0x00, 0x12, 0x34, 0x7e, 0x02, 0xaa, 0x03, 0xaa, 0x04, 0xaa, 0x00, 0x00};
    uint8_t request[sizeof(base3)];
    memcpy(request, base3, sizeof(request));
    crc = netatmo_crc16(request, 11);
    request[11] = (uint8_t)(crc >> 8);
    request[12] = (uint8_t)crc;
    Bits air = {0};
    put_frame(&air, 0xe9c8, request, sizeof(request));
    Sink heard = run(&air, 38);
    assert(heard.count == 1 && heard.last.kind == NetatmoKindBase);
    assert(heard.last.link_count == 3 && heard.last.links[2].module == 4);
    assert(heard.last.links[2].value == 0xaa);

    /* Undocumented length without a clean preamble: only accepted once the
     * station's sync word has been learned from a normal frame. */
    uint8_t odd[24] = {21, 0x01, 0x12, 0x34, 0x03};
    crc = netatmo_crc16(odd, 22);
    odd[22] = (uint8_t)(crc >> 8);
    odd[23] = (uint8_t)crc;
    static const uint8_t odd_sync[2] = {0xe9, 0xc8};
    for(int learned = 0; learned < 2; ++learned) {
        Bits mix = {0};
        if(learned) put_frame(&mix, 0xe9c8, request, sizeof(request));
        put(&mix, gap, 24);
        put(&mix, odd_sync, 16);
        put(&mix, odd, sizeof(odd) * 8);
        heard = run(&mix, 38);
        assert(heard.count == learned * 2);
        assert(!learned || heard.last.kind == NetatmoKindOther);
    }

    /* Two stations with different sync words taking turns. */
    Bits both = {0};
    for(int turn = 0; turn < 3; ++turn) {
        put_frame(&both, 0xe9c8, request, sizeof(request));
        put(&both, gap, 13);
        put_frame(&both, 0xd391, outdoor, sizeof(outdoor));
        put(&both, gap, 18);
    }
    heard = run(&both, 38);
    assert(heard.count == 6);
    assert(heard.first.id == 0x0012347e && heard.first.sync == 0xe9c8);
    assert(heard.last.id == 0x015a9102 && heard.last.sync == 0xd391);

    /* List grouped by station, whatever order the devices are heard in. */
    static const NetatmoReading station[7] = {
        {.id = 0x00000001, .kind = NetatmoKindBase, .sync = 0xe9c8},
        {.id = 0x01000002, .kind = NetatmoKindModule, .sync = 0xe9c8},
        {.id = 0x01000003, .kind = NetatmoKindIndoor, .sync = 0xe9c8},
        {.id = 0x01000004, .kind = NetatmoKindOther, .sync = 0xe9c8},
        {.id = 0x00000009, .kind = NetatmoKindBase, .sync = 0xd391},
        {.id = 0x01000001, .kind = NetatmoKindOutdoor, .sync = 0xd391},
        {.id = 0x01000005, .kind = NetatmoKindWind, .sync = 0xd391},
    };
    for(int round = 0; round < 2000; ++round) {
        int order[7] = {0, 1, 2, 3, 4, 5, 6};
        for(int i = 6; i > 0; --i) {
            int k = rnd() % (i + 1);
            int swap = order[i];
            order[i] = order[k];
            order[k] = swap;
        }
        const NetatmoReading* list[7];
        for(uint8_t n = 0; n < 7; ++n) {
            const NetatmoReading* added = &station[order[n]];
            uint8_t pos = netatmo_list_position(list, n, added);
            assert(pos <= n);
            for(uint8_t i = n; i > pos; --i)
                list[i] = list[i - 1];
            list[pos] = added;
        }
        /* The station heard first is on top; inside, the order is fixed. */
        bool first = order[0] < 4;
        for(int i = 0; i < 7; ++i)
            assert(list[i] == &station[first ? i : (i + 4) % 7]);
    }

    /* Blocked devices */
    {
        volatile uint32_t blocked[4];
        assert(
            netatmo_blocklist_parse(
                "015A9102\r\n# note\n015a9103 garden\n015A91\n015A91044\n00000000\n015A9102\n005A907E",
                blocked,
                4) == 3);
        assert(blocked[0] == 0x015A9102 && blocked[1] == 0x015A9103);
        assert(blocked[2] == 0x005A907E && blocked[3] == 0);
        assert(!netatmo_is_blocked(blocked, 4, 0) && !netatmo_is_blocked(blocked, 4, 1));
        assert(netatmo_blocklist_parse("015A9102\n015A9103\n", blocked, 1) == 1);
        assert(netatmo_blocklist_parse("", blocked, 4) == 0 && blocked[0] == 0);

        Bits b = {0};
        put_frame(&b, 0x1234, base, sizeof(base));
        put_frame(&b, 0x1234, wind, sizeof(wind));
        for(int round = 0; round < 3; ++round) {
            /* none, the base station, the wind gauge */
            blocked[2] = round == 1 ? 0x005A907E : round == 2 ? 0x015A9103 : 0;
            NetatmoStream s;
            netatmo_stream_reset(&s);
            s.blocked = blocked;
            s.blocked_max = 4;
            netatmo_stream_restart(&s);
            Sink sink = {0};
            netatmo_stream_feed(&s, b.data, b.bits / 8 + 1, on_frame, &sink);
            assert(sink.count == (round ? 1 : 2));
            assert(sink.last.kind == (round == 2 ? NetatmoKindBase : NetatmoKindWind));
        }
    }

    /* 10 minutes of noise at 100 kbit/s. */
    Sink ghosts = {0};
    NetatmoStream stream;
    netatmo_stream_reset(&stream);
    for(int i = 0; i < 7500000 / 64; ++i) {
        uint8_t noise[64];
        for(size_t k = 0; k < sizeof(noise); ++k)
            noise[k] = rnd();
        netatmo_stream_feed(&stream, noise, sizeof(noise), on_frame, &ghosts);
    }
    printf("ghost frames in 10 min of noise: %d\n", ghosts.count);
    assert(ghosts.count <= 1);

    /* Levels for the icons */
    assert(netatmo_battery_level(NetatmoKindIndoor, 4559) == 0);
    assert(netatmo_battery_level(NetatmoKindIndoor, 4920) == 2);
    assert(netatmo_battery_level(NetatmoKindIndoor, 5639) == 3);
    assert(netatmo_battery_level(NetatmoKindIndoor, 6500) == 4);
    assert(netatmo_battery_level(NetatmoKindOutdoor, 5000) == 3);
    assert(netatmo_battery_level(NetatmoKindWind, 4769) == 1);
    assert(netatmo_link_level(NETATMO_NO_SIGNAL) == 0);
    assert(netatmo_link_level(-90) == 1);
    assert(netatmo_link_level(-89) == 2);
    assert(netatmo_link_level(-76) == 2);
    assert(netatmo_link_level(-75) == 3);

    printf("All protocol tests passed.\n");
    return 0;
}
