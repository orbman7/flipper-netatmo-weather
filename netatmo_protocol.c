#include "netatmo_protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYNC_A 0xE712 /* rtl_433 PR 3396 */
#define SYNC_B 0x8E4B /* rtl_433 issue 3649, recovered from the posted frames */

/* CRC-16, poly 0x8005, init 0xFFFF, MSB first (same as the CC11xx CRC). */
uint16_t netatmo_crc16(const uint8_t* data, size_t size) {
    uint16_t crc = 0xffff;
    for(size_t i = 0; i < size; ++i) {
        crc ^= (uint16_t)(data[i] << 8);
        for(int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x8005) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static int16_t le16(const uint8_t* p) {
    return (int16_t)(uint16_t)(p[0] | (p[1] << 8));
}

/* sqrtf()/atan2f()/expf() are not exported to Flipper apps. */
static float sqrt_approx(float value) {
    if(value <= 0.0f) return 0.0f;
    float x = value > 1.0f ? value : 1.0f;
    for(int i = 0; i < 24; ++i) {
        float next = 0.5f * (x + value / x);
        if(next >= x) break;
        x = next;
    }
    return x;
}

/* e^x for |x| <= 10 (limited to that range), accurate to about 0.01%. */
static float exp_approx(float x) {
    if(x > 10.0f) x = 10.0f;
    if(x < -10.0f) x = -10.0f;
    float t = x / 64.0f;
    float y = 1.0f + t * (1.0f + t * (0.5f + t * (1.0f / 6.0f + t / 24.0f)));
    for(int i = 0; i < 6; ++i)
        y *= y;
    return y;
}

/* Angle in degrees, -180..180, accurate to about 0.001 degree. */
static float atan2_deg(float y, float x) {
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    if(ax == 0.0f && ay == 0.0f) return 0.0f;
    bool swap = ay > ax;
    float z = swap ? ax / ay : ay / ax;
    float z2 = z * z;
    float a = z * (0.9998660f +
                   z2 * (-0.3302995f + z2 * (0.1801410f + z2 * (-0.0851330f + z2 * 0.0208351f))));
    a *= 57.2957795f;
    if(swap) a = 90.0f - a;
    if(x < 0.0f) a = 180.0f - a;
    return y < 0.0f ? -a : a;
}

float netatmo_fahrenheit(float celsius) {
    float value = celsius * 1.8f + 32.0f;
    /* -17.8 C is -0.04 F, which would be printed as "-0.0" */
    return (value > -0.05f && value < 0.0f) ? 0.0f : value;
}

/* Noise passes the 16-bit CRC now and then.  These limits are far outside what
 * four batteries can deliver, so they only stop frames that cannot be real. */
static bool battery_plausible(uint16_t mv) {
    return mv >= 2500 && mv <= 8000;
}

/* Returns false if a value is impossible, as in all decoders below. */
static bool decode_temp_hum(const uint8_t* b, NetatmoReading* out) {
    /*
     * Outdoor and indoor modules share this frame, but the outdoor module
     * sends its battery voltage in units of 2 mV and the indoor one in 1 mV.
     * With four AAA cells (3.5 to 7 V) the raw ranges do not overlap, which
     * is the only known way to tell the two apart.
     */
    uint16_t battery_raw = (uint16_t)(b[7] | (b[8] << 8));
    if(battery_raw < 3500) {
        out->kind = NetatmoKindOutdoor;
        out->battery_mv = (uint16_t)(battery_raw * 2);
    } else {
        out->kind = NetatmoKindIndoor;
        out->battery_mv = battery_raw;
    }
    out->firmware = b[17];
    out->fields |= NetatmoFieldBattery | NetatmoFieldFirmware;

    int16_t temp_raw = le16(&b[22]);
    if(temp_raw < -600 || temp_raw > 900 || b[25] > 100) return false;
    out->temp_c = temp_raw * 0.1f;
    out->humidity = b[25];
    out->fields |= NetatmoFieldTemp | NetatmoFieldHumidity;
    return true;
}

static bool decode_wind(const uint8_t* b, NetatmoReading* out) {
    out->kind = NetatmoKindWind;
    out->battery_mv = (uint16_t)(b[7] | (b[8] << 8));
    out->firmware = b[17];
    out->fields |= NetatmoFieldBattery | NetatmoFieldFirmware;

    /* Two measurements on each of the two diagonal ultrasonic paths, in
     * 0.1 km/h; averaging the pair gives the 0.05 factor below. */
    float w315 = (float)(le16(&b[25]) + le16(&b[27]));
    float w45 = (float)(le16(&b[29]) + le16(&b[31]));
    float speed = sqrt_approx(w315 * w315 + w45 * w45) * 0.05f;
    if(speed >= 400.0f) return false;
    out->wind_kmh = speed;
    out->wind_dir_deg = (uint16_t)((int)(atan2_deg(w45, w315) + 315.0f) % 360);
    out->fields |= NetatmoFieldWind;
    return true;
}

bool netatmo_decode_frame(const uint8_t* b, size_t size, NetatmoReading* out) {
    if(size < 1) return false;
    uint8_t len = b[0];
    if(len < NETATMO_LEN_MIN || len > NETATMO_LEN_MAX) return false;
    size_t total = (size_t)len + 3;
    if(size < total) return false;
    if(netatmo_crc16(b, (size_t)len + 1) != (uint16_t)((b[len + 1] << 8) | b[len + 2])) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    memcpy(out->raw, b, total);
    out->raw_size = (uint8_t)total;
    out->id = ((uint32_t)b[1] << 24) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 8) | b[4];

    /*
     * The known base ID starts with 0x00 and known module IDs with 0x01.  A
     * base with a single module sends a 6-byte request, the same length as a
     * module status frame, so the length alone cannot tell them apart.
     */
    if(b[1] == 0x00 && (len % 2) == 0 && len <= 4 + 2 * NETATMO_LINKS_MAX) {
        out->kind = NetatmoKindBase;
        for(uint8_t pos = 5; pos < len; pos += 2) {
            out->links[out->link_count].module = b[pos];
            out->links[out->link_count].value = b[pos + 1];
            out->link_count++;
        }
        return true;
    }

    if(len >= NETATMO_LEN_STATUS) {
        out->link_db = (int8_t)b[6];
        out->fields |= NetatmoFieldLink;
    }

    switch(len) {
    case NETATMO_LEN_STATUS:
        out->kind = NetatmoKindModule;
        break;
    case NETATMO_LEN_TEMP_HUM:
        if(!decode_temp_hum(b, out)) return false;
        break;
    case NETATMO_LEN_CO2:
    case NETATMO_LEN_CO2_EXT:
        if(!decode_temp_hum(b, out)) return false;
        out->kind = NetatmoKindIndoor;
        out->battery_mv = (uint16_t)(b[7] | (b[8] << 8));
        if(b[26] == 0x0e) {
            out->co2_raw = (uint32_t)b[27] | ((uint32_t)b[28] << 8) | ((uint32_t)b[29] << 16) |
                           ((uint32_t)b[30] << 24);
            out->fields |= NetatmoFieldCo2;
        }
        break;
    case NETATMO_LEN_WIND:
        if(!decode_wind(b, out)) return false;
        break;
    default:
        out->kind = NetatmoKindOther;
        /* Byte 6 is only known to be a signal level in the documented frames. */
        out->fields = 0;
        break;
    }
    /* A received signal is always below 0 dB. */
    if((out->fields & NetatmoFieldLink) && out->link_db > 0) return false;
    if((out->fields & NetatmoFieldBattery) && !battery_plausible(out->battery_mv)) return false;
    return true;
}

void netatmo_as_indoor(NetatmoReading* reading) {
    if(reading->kind != NetatmoKindOutdoor) return;
    reading->kind = NetatmoKindIndoor;
    reading->battery_mv /= 2; /* see decode_temp_hum() */
}

uint8_t netatmo_list_position(
    const NetatmoReading* const* list,
    uint8_t count,
    const NetatmoReading* added) {
    uint8_t pos = 0;
    while(pos < count && list[pos]->sync != added->sync)
        pos++;
    for(; pos < count && list[pos]->sync == added->sync; ++pos) {
        bool base = list[pos]->kind == NetatmoKindBase;
        bool added_base = added->kind == NetatmoKindBase;
        if(added_base != base ? added_base : added->id < list[pos]->id) break;
    }
    return pos;
}

const char* netatmo_kind_name(NetatmoKind kind) {
    switch(kind) {
    case NetatmoKindOutdoor:
        return "Outdoor";
    case NetatmoKindIndoor:
        return "Indoor";
    case NetatmoKindWind:
        return "Wind";
    case NetatmoKindBase:
        return "Base";
    case NetatmoKindOther:
        return "Unknown";
    default:
        return "Module";
    }
}

bool netatmo_csv_row(
    const NetatmoReading* reading,
    const char* time,
    uint16_t co2_ppm,
    int rssi,
    char* out,
    size_t size) {
    char temp[12] = "", humidity[8] = "", ppm[8] = "", co2[12] = "";
    char wind[12] = "", wind_dir[8] = "", battery[8] = "", link[8] = "";
    char raw[NETATMO_FRAME_MAX * 2 + 1] = "";
    uint8_t fields = reading->fields;

    if(fields & NetatmoFieldTemp) {
        snprintf(temp, sizeof(temp), "%.1f", (double)reading->temp_c);
    }
    if(fields & NetatmoFieldHumidity) {
        snprintf(humidity, sizeof(humidity), "%u", reading->humidity);
    }
    if(fields & NetatmoFieldCo2) {
        snprintf(co2, sizeof(co2), "%lu", (unsigned long)reading->co2_raw);
        if(co2_ppm) snprintf(ppm, sizeof(ppm), "%u", co2_ppm);
    }
    if(fields & NetatmoFieldWind) {
        snprintf(wind, sizeof(wind), "%.1f", (double)reading->wind_kmh);
        snprintf(wind_dir, sizeof(wind_dir), "%u", reading->wind_dir_deg);
    }
    if(fields & NetatmoFieldBattery) {
        snprintf(battery, sizeof(battery), "%u", reading->battery_mv);
    }
    if((fields & NetatmoFieldLink) && reading->link_db > NETATMO_NO_SIGNAL) {
        snprintf(link, sizeof(link), "%d", reading->link_db);
    }
    if(reading->kind == NetatmoKindOther) {
        for(uint8_t i = 0; i < reading->raw_size && i < NETATMO_FRAME_MAX; ++i) {
            snprintf(&raw[i * 2], 3, "%02X", reading->raw[i]);
        }
    }
    if(reading->kind == NetatmoKindBase) {
        for(uint8_t i = 0; i < reading->link_count; ++i) {
            if(i) raw[i * 3 - 1] = ' ';
            snprintf(&raw[i * 3], 3, "%02X", reading->links[i].module);
        }
    }

    int length = snprintf(
        out,
        size,
        "%s,%08lX,%s,%s,%s,%s,%s,%s,%s,%s,%s,%d,%s\n",
        time,
        (unsigned long)reading->id,
        netatmo_kind_name(reading->kind),
        temp,
        humidity,
        ppm,
        co2,
        wind,
        wind_dir,
        battery,
        link,
        rssi,
        raw);
    return length > 0 && (size_t)length < size;
}

/* Limits published for the Netatmo cloud API's battery_vp and rf_status values. */
uint8_t netatmo_battery_level(NetatmoKind kind, uint16_t battery_mv) {
    static const uint16_t indoor[] = {4560, 4920, 5280, 5640};
    static const uint16_t wind[] = {4360, 4770, 5180, 5590};
    static const uint16_t other[] = {4000, 4500, 5000, 5500};
    const uint16_t* limits = kind == NetatmoKindIndoor ? indoor :
                             kind == NetatmoKindWind   ? wind :
                                                         other;
    uint8_t level = 0;
    while(level < NETATMO_BATTERY_FULL && battery_mv >= limits[level])
        level++;
    return level;
}

uint8_t netatmo_link_level(int link_db) {
    if(link_db <= NETATMO_NO_SIGNAL) return 0;
    if(link_db <= -90) return 1;
    return link_db <= -76 ? 2 : NETATMO_LINK_FULL;
}

uint16_t netatmo_co2_ppm(const NetatmoCo2Cal* cal, uint32_t raw) {
    float delta = (float)((int64_t)cal->raw - (int64_t)raw);
    float ppm = ((float)cal->ppm + NETATMO_CO2_OFFSET) * exp_approx(delta * NETATMO_CO2_RATE) -
                NETATMO_CO2_OFFSET;
    if(ppm < 300.0f) return 300;
    if(ppm > 5000.0f) return 5000;
    return (uint16_t)(ppm + 0.5f);
}

bool netatmo_co2_below_fresh_air(const NetatmoCo2Cal* cal, uint32_t raw) {
    if((int64_t)raw - (int64_t)cal->raw > NETATMO_CO2_RISE_MAX) return false;
    return netatmo_co2_ppm(cal, raw) < NETATMO_FRESH_AIR_PPM;
}

bool netatmo_co2_match(
    const NetatmoCo2Sample* samples,
    uint8_t count,
    uint32_t now,
    NetatmoCo2Match* match) {
    const uint32_t minute = 60 * 1000;
    uint32_t newest = 20 * minute + 1;
    uint32_t late = 0;
    uint64_t sum = 0;
    uint8_t used = 0;
    memset(match, 0, sizeof(*match));
    for(uint8_t i = 0; i < count; ++i) {
        uint32_t raw = samples[i].raw;
        if(!raw) continue;
        uint32_t age = now - samples[i].time;
        if(age < newest) {
            newest = age;
            late = raw;
        }
        if(age > 10 * minute) continue;
        if(!used || raw < match->lowest) match->lowest = raw;
        if(raw > match->highest) match->highest = raw;
        sum += raw;
        used++;
    }
    if(used) {
        match->raw = (uint32_t)((sum + used / 2) / used);
    } else {
        match->raw = match->lowest = match->highest = late;
    }
    return match->raw != 0;
}

/* "2026-12-24" as 20261224, or 0 if there is no valid date.  Moves *pos behind
 * a valid one. */
static uint32_t parse_date(const char** pos) {
    const char* text = *pos;
    unsigned long part[3];
    for(uint8_t i = 0; i < 3; ++i) {
        while(i == 0 && *text == ' ')
            text++;
        if(*text < '0' || *text > '9') return 0;
        char* end;
        part[i] = strtoul(text, &end, 10);
        if(i < 2 && *end != '-') return 0;
        text = i < 2 ? end + 1 : end;
    }
    if(part[0] < 2000 || part[0] > 2099 || part[1] < 1 || part[1] > 12 || part[2] < 1 ||
       part[2] > 31) {
        return 0;
    }
    *pos = text;
    return (uint32_t)(part[0] * 10000 + part[1] * 100 + part[2]);
}

uint8_t netatmo_co2_cal_parse(const char* text, NetatmoCo2Cal* cals, uint8_t max) {
    uint8_t count = 0;
    while(*text && count < max) {
        /* Copy one line, so that strtoul() cannot run on into the next one. */
        char line[64];
        size_t length = strcspn(text, "\n");
        size_t used = length < sizeof(line) ? length : sizeof(line) - 1;
        memcpy(line, text, used);
        line[used] = '\0';
        text += length;
        if(*text) text++;

        char* pos = line;
        unsigned long id = strtoul(pos, &pos, 16);
        unsigned long raw = strtoul(pos, &pos, 10);
        unsigned long ppm = strtoul(pos, &pos, 10);
        if(!id || !raw || !ppm || ppm > 5000) continue;
        cals[count].id = (uint32_t)id;
        cals[count].raw = (uint32_t)raw;
        cals[count].ppm = (uint16_t)ppm;
        const char* dates = pos;
        cals[count].date = parse_date(&dates);
        cals[count].checked = cals[count].date ? parse_date(&dates) : 0;
        count++;
    }
    return count;
}

uint32_t netatmo_csv_date(const char* name) {
    /* Strict, because files are deleted by this date. */
    static const char pattern[] = "0000-00-00.csv";
    if(strlen(name) != sizeof(pattern) - 1) return 0;
    for(uint8_t i = 0; pattern[i]; ++i) {
        bool digit = name[i] >= '0' && name[i] <= '9';
        if(pattern[i] == '0' ? !digit : name[i] != pattern[i]) return 0;
    }
    return parse_date(&name);
}

void netatmo_stream_reset(NetatmoStream* stream) {
    memset(stream, 0, sizeof(*stream));
}

void netatmo_stream_restart(NetatmoStream* stream) {
    stream->history = 0;
    stream->active = 0;
}

static bool length_is_known(uint8_t len) {
    return len == NETATMO_LEN_STATUS || len == 0x08 || len == NETATMO_LEN_TEMP_HUM ||
           len == NETATMO_LEN_CO2 || len == NETATMO_LEN_CO2_EXT || len == NETATMO_LEN_WIND;
}

/*
 * Decide whether the last 40 bits look like preamble(16) | sync(16) | LEN(8).
 * The less certain the match, the more preamble is demanded, which keeps the
 * rate of random 16-bit CRC hits on noise down to about one a day.
 */
static bool is_frame_start(uint64_t history, uint16_t learned_sync) {
    uint8_t len = (uint8_t)history;
    if(len < NETATMO_LEN_MIN || len > NETATMO_LEN_MAX) return false;

    uint16_t sync = (uint16_t)(history >> 8);
    uint16_t preamble = (uint16_t)(history >> 24);
    /* This station's sync word is known: accept every length behind it. */
    if(learned_sync && sync == learned_sync) return true;
    if(!length_is_known(len)) return preamble == 0xaaaa || preamble == 0x5555;
    if(sync == SYNC_A || sync == SYNC_B) return true;
    preamble &= 0x0fff;
    return preamble == 0x0aaa || preamble == 0x0555;
}

/*
 * The CC1101's bit clock has nothing to follow during the long runs of zero
 * bytes in the reading frames and sometimes loses a bit there.  Put one zero
 * bit back into each long run in turn and let the CRC decide.  At most a few
 * variants are tried, and only for frames behind the station's own sync word.
 */
static bool repair_lost_zero(const uint8_t* data, uint8_t size, NetatmoReading* out) {
    uint16_t bits = (uint16_t)(size * 8);
    uint16_t run = 0;
    for(uint16_t pos = 0; pos < bits; ++pos) {
        if((data[pos / 8] >> (7 - pos % 8)) & 1) {
            run = 0;
            continue;
        }
        if(++run != 24) continue;

        uint8_t fixed[NETATMO_FRAME_MAX];
        uint8_t at = (uint8_t)(pos / 8);
        uint8_t keep = (uint8_t)(0xff << (7 - pos % 8)); /* bits up to pos */
        memcpy(fixed, data, size);
        for(uint8_t i = size - 1; i > at; --i) {
            fixed[i] = (uint8_t)((data[i] >> 1) | (data[i - 1] << 7));
        }
        fixed[at] = (uint8_t)((data[at] & keep) | ((data[at] >> 1) & (uint8_t)~keep));
        /* The bit following pos is now the inserted zero. */
        if(pos % 8 != 7) {
            fixed[at] &= (uint8_t) ~(0x80 >> (pos % 8 + 1));
        } else {
            fixed[at + 1] &= 0x7f;
        }
        if(netatmo_decode_frame(fixed, size, out)) return true;
    }
    return false;
}

static void open_slot(NetatmoStream* stream) {
    uint8_t len = (uint8_t)stream->history;
    uint16_t sync = (uint16_t)(stream->history >> 8);
    bool strong = length_is_known(len) || (stream->learned_sync && sync == stream->learned_sync);
    int free_slot = -1;
    for(int i = 0; i < NETATMO_SLOTS; ++i) {
        if(!(stream->active & (1u << i))) {
            free_slot = i;
            break;
        }
        if(strong && !stream->slots[i].strong) free_slot = i;
    }
    if(free_slot < 0) return;

    NetatmoSlot* slot = &stream->slots[free_slot];
    stream->active |= (uint16_t)(1u << free_slot);
    slot->strong = strong;
    slot->size = (uint8_t)(len + 3);
    slot->sync = sync;
    slot->data[0] = len;
    slot->count = 1;
    slot->bits = 0;
    slot->acc = 0;
}

bool netatmo_is_blocked(const volatile uint32_t* blocked, uint8_t max, uint32_t id) {
    if(!id) return false;
    for(uint8_t i = 0; i < max; ++i) {
        if(blocked[i] == id) return true;
    }
    return false;
}

uint8_t netatmo_blocklist_parse(const char* text, volatile uint32_t* blocked, uint8_t max) {
    uint8_t count = 0;
    for(uint8_t i = 0; i < max; ++i)
        blocked[i] = 0;
    while(*text && count < max) {
        uint32_t id = 0;
        uint8_t digits = 0;
        for(; digits < 8; ++digits) {
            char c = text[digits];
            if(c >= '0' && c <= '9') {
                id = id << 4 | (uint32_t)(c - '0');
            } else if(c >= 'A' && c <= 'F') {
                id = id << 4 | (uint32_t)(c - 'A' + 10);
            } else if(c >= 'a' && c <= 'f') {
                id = id << 4 | (uint32_t)(c - 'a' + 10);
            } else {
                break;
            }
        }
        bool whole = digits == 8 && (!text[8] || strchr(" \t\r\n", text[8]));
        if(whole && id && !netatmo_is_blocked(blocked, max, id)) blocked[count++] = id;
        text += strcspn(text, "\n");
        if(*text) text++;
    }
    return count;
}

void netatmo_stream_feed(
    NetatmoStream* stream,
    const uint8_t* data,
    size_t size,
    NetatmoFrameCallback callback,
    void* context) {
    for(size_t n = 0; n < size; ++n) {
        for(int shift = 7; shift >= 0; --shift) {
            uint8_t bit = (data[n] >> shift) & 1;

            uint16_t pending = stream->active;
            for(int i = 0; pending; ++i, pending >>= 1) {
                if(!(pending & 1)) continue;
                NetatmoSlot* slot = &stream->slots[i];
                slot->acc = (uint8_t)((slot->acc << 1) | bit);
                if(++slot->bits < 8) continue;
                slot->bits = 0;
                slot->data[slot->count++] = slot->acc;
                if(slot->count < slot->size) continue;
                stream->active &= (uint16_t) ~(1u << i);
                const uint8_t* b = slot->data;
                uint32_t id = (uint32_t)b[1] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 8 |
                              b[4];
                if(netatmo_is_blocked(stream->blocked, stream->blocked_max, id)) continue;
                NetatmoReading reading;
                bool valid = netatmo_decode_frame(slot->data, slot->size, &reading);
                if(!valid && stream->learned_sync && slot->sync == stream->learned_sync &&
                   (slot->data[0] == NETATMO_LEN_TEMP_HUM || slot->data[0] == NETATMO_LEN_CO2 ||
                    slot->data[0] == NETATMO_LEN_CO2_EXT)) {
                    valid = repair_lost_zero(slot->data, slot->size, &reading) &&
                            !netatmo_is_blocked(stream->blocked, stream->blocked_max, reading.id);
                }
                if(valid) {
                    reading.sync = slot->sync;
                    if(reading.kind != NetatmoKindOther) stream->learned_sync = slot->sync;
                    callback(&reading, context);
                }
            }

            stream->history = (stream->history << 1) | bit;
            if(is_frame_start(stream->history, stream->learned_sync)) open_slot(stream);
        }
    }
}
