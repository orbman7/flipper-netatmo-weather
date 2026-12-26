/* Device list and detail page. */
#include "app.h"

/*
 * ViewDispatcher/View passes the view *model* to draw callbacks (input
 * callbacks get view context instead).  The model is therefore a pointer slot
 * holding the App instance; reading the view context in a draw callback would
 * interpret one byte of heap as the whole app state.
 */
App* app_from_model(void* context) {
    return *(App**)context;
}

void refresh_view(View* view) {
    with_view_model(view, App * *model, { UNUSED(model); }, true);
}

static void format_age(uint32_t ticks, char* out, size_t size) {
    uint32_t age_s = ticks / 1000;
    if(age_s < 60) {
        snprintf(out, size, "%lus", (unsigned long)age_s);
    } else if(age_s < 3600) {
        snprintf(out, size, "%lum", (unsigned long)(age_s / 60));
    } else {
        snprintf(out, size, "%luh", (unsigned long)(age_s / 3600));
    }
}

static char kind_char(NetatmoKind kind) {
    switch(kind) {
    case NetatmoKindOutdoor:
        return 'O';
    case NetatmoKindIndoor:
        return 'I';
    case NetatmoKindWind:
        return 'W';
    case NetatmoKindBase:
        return 'B';
    case NetatmoKindOther:
        return '?';
    default:
        return 'M';
    }
}

static void format_db(int value, char* out, size_t size) {
    if(value <= NETATMO_NO_SIGNAL) {
        snprintf(out, size, "none");
    } else {
        snprintf(out, size, "%ddB", value);
    }
}

static void format_temp(const NetatmoReading* data, bool fahrenheit, char* out, size_t size) {
    float value = fahrenheit ? netatmo_fahrenheit(data->temp_c) : data->temp_c;
    snprintf(out, size, "%.1f%c", (double)value, fahrenheit ? 'F' : 'C');
}

static void format_temp_hum(const NetatmoReading* data, bool fahrenheit, char* out, size_t size) {
    char temp[10];
    char hum[8] = "--%";
    if(data->fields & NetatmoFieldTemp) {
        format_temp(data, fahrenheit, temp, sizeof(temp));
    } else {
        snprintf(temp, sizeof(temp), "--.-%c", fahrenheit ? 'F' : 'C');
    }
    if(data->fields & NetatmoFieldHumidity) {
        snprintf(hum, sizeof(hum), "%u%%", data->humidity);
    }
    snprintf(out, size, "%s %s", temp, hum);
}

static const char* wind_dir_cardinal(float deg) {
    static const char* const dirs[16] = {
        "N",
        "NNE",
        "NE",
        "ENE",
        "E",
        "ESE",
        "SE",
        "SSE",
        "S",
        "SSW",
        "SW",
        "WSW",
        "W",
        "WNW",
        "NW",
        "NNW",
    };
    int32_t d = ((int32_t)(deg + 0.5f)) % 360;
    if(d < 0) d += 360;
    return dirs[((d * 2 + 22) / 45) % 16];
}

static void
    format_list_value(const Sensor* sensor, uint8_t mode, bool fahrenheit, char* out, size_t size) {
    const NetatmoReading* data = &sensor->data;

    switch(mode) {
    case ListReadingCo2:
        if(sensor->co2_ppm) {
            snprintf(out, size, "%uppm", sensor->co2_ppm);
        } else if(data->fields & NetatmoFieldCo2) {
            snprintf(out, size, "raw %lu", (unsigned long)data->co2_raw);
        } else {
            snprintf(out, size, "--");
        }
        break;
    case ListReadingModule:
        /* Icons instead, see draw_module_state() */
        snprintf(out, size, data->fields & (NetatmoFieldBattery | NetatmoFieldLink) ? "" : "--");
        break;
    case ListReadingSignal:
        snprintf(out, size, "%d", sensor->rssi); /* dBm, see draw_main() */
        break;
    default:
        if(data->kind == NetatmoKindOutdoor || data->kind == NetatmoKindIndoor) {
            format_temp_hum(data, fahrenheit, out, size);
        } else if(data->fields & NetatmoFieldWind) {
            snprintf(
                out,
                size,
                "%.0fkm/h %s",
                (double)data->wind_kmh,
                wind_dir_cardinal(data->wind_dir_deg));
        } else if(data->kind == NetatmoKindBase) {
            snprintf(out, size, "%u module%s", data->link_count, data->link_count == 1 ? "" : "s");
        } else if(data->kind == NetatmoKindOther) {
            snprintf(out, size, "%u bytes", data->raw[0]);
        } else {
            snprintf(out, size, "waiting");
        }
        break;
    }
}

/* Text in FontKeyboard on a box in the current colour, for a high CO2 level. */
static void draw_inverse(Canvas* canvas, uint8_t x, uint8_t y, const char* text, Color box) {
    canvas_set_color(canvas, box);
    canvas_draw_box(canvas, x - 1, y - 8, strlen(text) * 6 + 1, 10);
    canvas_set_color(canvas, box == ColorBlack ? ColorWhite : ColorBlack);
    canvas_draw_str(canvas, x, y, text);
    canvas_set_color(canvas, box);
}

/* XBM: one byte per row, leftmost pixel in the lowest bit */
static const uint8_t radio_symbol[] = {0x3E, 0x41, 0x1C, 0x22, 0x08}; /* 7x5 */
static const uint8_t tiny_circle[] = {0x02, 0x05, 0x02}; /* 3x3 */
/* 6 x 6: the value is old */
static const uint8_t small_clock[] = {0x1e, 0x25, 0x25, 0x2d, 0x21, 0x1e};
static const uint8_t small_percent[] = {0x05, 0x04, 0x02, 0x01, 0x05}; /* 3x5 */

/* 14x7: an outline with up to four bars */
static void draw_battery(Canvas* canvas, uint8_t x, uint8_t y, uint8_t level) {
    canvas_draw_frame(canvas, x, y, 13, 7);
    canvas_draw_line(canvas, x + 13, y + 2, x + 13, y + 4);
    for(uint8_t i = 0; i < level; ++i) {
        canvas_draw_box(canvas, x + 1 + i * 3, y + 1, 2, 5);
    }
}

/* 11x7 wireless symbol: a dot and two arcs.  Missing ones are only dotted. */
static void draw_link(Canvas* canvas, uint8_t x, uint8_t y, uint8_t level) {
    static const uint16_t parts[NETATMO_LINK_FULL][7] = {
        {0, 0, 0, 0, 0x070, 0x070, 0x020},
        {0, 0, 0x0F8, 0x104, 0, 0, 0},
        {0x1FC, 0x202, 0x401, 0, 0, 0, 0},
    };
    for(uint8_t part = 0; part < NETATMO_LINK_FULL; ++part) {
        for(uint8_t row = 0; row < 7; ++row) {
            for(uint8_t col = 0; col < 11; ++col) {
                if(!(parts[part][row] & (1u << col))) continue;
                if(part < level || (row % 2 == 0 && col % 2 == part % 2)) {
                    canvas_draw_dot(canvas, x + col, y + row);
                }
            }
        }
    }
}

static void draw_module_state(Canvas* canvas, const NetatmoReading* data, uint8_t text_y) {
    if(data->fields & NetatmoFieldBattery) {
        draw_battery(canvas, 88, text_y - 7, netatmo_battery_level(data->kind, data->battery_mv));
    }
    if(data->fields & NetatmoFieldLink) {
        draw_link(canvas, 109, text_y - 7, netatmo_link_level(data->link_db));
    }
}

/* The longer, the nearer: from -100 dBm, hardly received, to -30 dBm.  Right next to a
 * device, -24 to -36 dBm were measured. */
static void draw_signal_bar(Canvas* canvas, uint8_t x, uint8_t text_y, int16_t rssi) {
    const int width = 28;
    int length = (rssi + 100) * width / 70;
    if(length < 1) length = 1;
    if(length > width) length = width;
    canvas_draw_frame(canvas, x, text_y - 7, width + 2, 7);
    canvas_draw_box(canvas, x + 1, text_y - 6, length, 5);
}

/* At the right edge, pointing left to the value: this device is the nearest. */
static void draw_nearest(Canvas* canvas, uint8_t text_y) {
    for(uint8_t i = 0; i < 3; ++i) {
        canvas_draw_line(canvas, 122 + i, text_y - 4 - i, 122 + i, text_y - 4 + i);
    }
    canvas_draw_line(canvas, 125, text_y - 4, 127, text_y - 4);
}

/* The device with the strongest signal, SENSOR_MAX if there is none.  An old signal
 * does not count.  The caller holds the mutex. */
static uint8_t nearest_device(const App* app) {
    uint8_t nearest = SENSOR_MAX;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(furi_get_tick() - sensor->last_seen > STALE_MS) continue;
        if(nearest == SENSOR_MAX || sensor->rssi > app->sensors[nearest].rssi) nearest = i;
    }
    return nearest;
}

static void draw_sensor_row(
    Canvas* canvas,
    const Sensor* sensor,
    uint8_t y,
    bool selected,
    uint8_t reading_mode,
    bool fahrenheit,
    bool inverse,
    bool nearest) {
    char value[24];
    char id[10];

    format_list_value(sensor, reading_mode, fahrenheit, value, sizeof(value));
    int pad = 11 - (int)strlen(value); /* free character cells before the value */
    if(pad < 0) pad = 0;
    snprintf(
        id, sizeof(id), "%c%08lX", kind_char(sensor->data.kind), (unsigned long)sensor->data.id);

    if(selected) {
        canvas_set_color(canvas, ColorBlack);
        canvas_draw_rbox(canvas, 0, y - 7, 128, 9, 2);
        canvas_set_color(canvas, ColorWhite);
    }

    /* The selected highlight is one pixel taller below the baseline, so
     * lower its text by one pixel to keep it visually centred. */
    uint8_t text_y = y + (selected ? 1 : 0);
    canvas_draw_str(canvas, 2, text_y, id);

    uint32_t age = sensor_age(sensor);
    if(reading_mode == ListReadingCo2 && (sensor->data.fields & NetatmoFieldCo2)) {
        age = furi_get_tick() - sensor->last_co2;
    } else if(reading_mode == ListReadingSignal) {
        age = furi_get_tick() - sensor->last_seen;
    }
    bool old = age > STALE_MS;

    /* The value ends at the right edge, 6 pixels per character.  A smaller
     * percent sign than the font's leaves 3 more pixels on the left. */
    uint8_t value_x = 56 + pad * 6;
    if(reading_mode == ListReadingSignal) value_x -= 2; /* room for the arrow */
    uint8_t clock_gap = old && pad ? 1 : 0;
    value_x -= clock_gap;
    size_t length = strlen(value);
    bool percent = length && value[length - 1] == '%';
    if(percent) {
        value[length - 1] = '\0';
        value_x += 3;
        canvas_draw_xbm(canvas, 119 - clock_gap, text_y - 5, 3, 5, small_percent);
    }
    /* If the symbols below still need room, move the first part of the value
     * into the space before the second one. */
    char* space = (pad == 0 || (pad == 1 && !percent)) ? strrchr(value, ' ') : NULL;
    if(space) {
        canvas_draw_str(canvas, value_x + (space + 1 - value) * 6, text_y, space + 1);
        *space = '\0';
        value_x += pad ? 2 : (percent ? 5 : 4);
    }
    if(inverse) {
        draw_inverse(canvas, value_x, text_y, value, selected ? ColorWhite : ColorBlack);
    } else {
        canvas_draw_str(canvas, value_x, text_y, value);
    }
    if(reading_mode == ListReadingModule) draw_module_state(canvas, &sensor->data, text_y);

    /* Just received: a radio symbol after a long frame, a tiny circle after any
     * other, right after the ID and centred on the text height.  Next to a wind
     * value of 11 characters, such as "100km/h NNE", only the circle fits. */
    uint32_t now = furi_get_tick();
    bool heard_long = sensor->last_long && now - sensor->last_long < HEARD_LONG_MS;
    bool room = pad || percent;
    if(heard_long && room) {
        canvas_draw_xbm(canvas, 56, text_y - 6, 7, 5, radio_symbol);
    } else if(heard_long || now - sensor->last_seen < HEARD_MS) {
        canvas_draw_xbm(canvas, room ? 58 : 56, text_y - 5, 3, 3, tiny_circle);
    }

    if(reading_mode == ListReadingSignal && !old) {
        draw_signal_bar(canvas, 66, text_y, sensor->rssi);
    }
    if(old) {
        canvas_draw_xbm(canvas, 122, text_y - 6, 6, 6, small_clock);
    } else if(nearest) {
        draw_nearest(canvas, text_y);
    }

    if(selected) {
        canvas_set_color(canvas, ColorBlack);
    }
}

/* Up to three lines at the bottom to choose from */
void draw_options(Canvas* canvas, const char* const* options, uint8_t count, uint8_t selected) {
    for(uint8_t i = 0; i < count; ++i) {
        uint8_t y = 42 + i * 10;
        if(i == selected) {
            canvas_draw_rbox(canvas, 0, y - 8, 128, 10, 2);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 6, y, options[i]);
        canvas_set_color(canvas, ColorBlack);
    }
}

void draw_main(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    uint8_t count;
    uint8_t selected;
    uint32_t frames;
    uint8_t list_reading;
    bool radio_ok;

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    count = app->sensor_count;
    selected = app->selected;
    list_reading = app->list_reading;
    frames = app->frames_total;
    radio_ok = app->radio_ok;
    bool blink_on = app->blink_on;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    const char* title = app->region_us ? "Netatmo 916.0" : "Netatmo 868.9";
    char status[24];
    if(!radio_ok) {
        snprintf(status, sizeof(status), "radio error");
    } else {
        /* The base station is not a module.  It sends every 6.4 s, so it is
         * only named while its signal is really there. */
        uint8_t modules = 0;
        uint8_t bases = 0;
        for(uint8_t i = 0; i < count; ++i) {
            const Sensor* sensor = &app->sensors[i];
            if(sensor->data.kind != NetatmoKindBase) {
                modules++;
            } else if(furi_get_tick() - sensor->last_seen < BASE_LOST_MS) {
                bases++;
            }
        }
        if(bases > 1) {
            snprintf(status, sizeof(status), "%u bases + %u", bases, modules);
            title = "Netatmo"; /* leaves room for the longer text */
        } else if(bases == 1) {
            snprintf(status, sizeof(status), "base + %u", modules);
        } else {
            snprintf(status, sizeof(status), "%u module%s", modules, modules == 1 ? "" : "s");
        }
    }
    if(radio_ok && count && list_reading == ListReadingCo2) title = "CO2 overview";
    if(radio_ok && count && list_reading == ListReadingModule) title = "Module status";
    bool finding = radio_ok && count && list_reading == ListReadingSignal;
    if(finding) {
        title = "Locate module";
        snprintf(status, sizeof(status), "signal, dBm");
    }
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, title);
    uint16_t title_width = canvas_string_width(canvas, title);
    canvas_set_font(canvas, FontSecondary);
    /* With several base stations it can be too long for a long title. */
    if(title_width + canvas_string_width(canvas, status) <= 120) {
        canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, status);
    }
    canvas_draw_line(canvas, 0, 11, 127, 11);

    if(count == 0) {
        canvas_set_font(canvas, FontPrimary);
        if(radio_ok) {
            canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignBottom, "Listening...");
            canvas_set_font(canvas, FontSecondary);
            char rssi_line[32];
            snprintf(
                rssi_line,
                sizeof(rssi_line),
                "%sbit/s   %ld dBm",
                radio_rate_name(app),
                (long)app->last_rssi_dbm);
            canvas_draw_str_aligned(canvas, 64, 35, AlignCenter, AlignBottom, rssi_line);
            canvas_draw_str_aligned(
                canvas,
                64,
                46,
                AlignCenter,
                AlignBottom,
                app->region_us ? "US band: experimental" : "Outdoor, indoor, wind");
        } else {
            canvas_draw_str_aligned(canvas, 64, 36, AlignCenter, AlignBottom, "Radio init failed");
        }
    } else {
        uint8_t first = 0;
        if(selected >= 4) first = selected - 3;
        /* Small arrows in the footer: there are more rows above / below. */
        for(uint8_t i = 0; i < 3; ++i) {
            if(first > 0) canvas_draw_line(canvas, 116 - i, 54 + i, 116 + i, 54 + i);
            if(first + 4 < count) canvas_draw_line(canvas, 116 - i, 62 - i, 116 + i, 62 - i);
        }
        uint8_t nearest = list_reading == ListReadingSignal ? nearest_device(app) : SENSOR_MAX;
        canvas_set_font(canvas, FontKeyboard);
        for(uint8_t row = 0; row < 4; ++row) {
            uint8_t index = first + row;
            if(index >= count) break;
            if(!app->sensors[index].used) continue;
            draw_sensor_row(
                canvas,
                &app->sensors[index],
                20 + row * 10,
                index == selected,
                list_reading,
                app->fahrenheit,
                list_reading == ListReadingCo2 && co2_is_high(app, &app->sensors[index]),
                index == nearest);
        }
    }

    canvas_set_color(canvas, ColorBlack);
    canvas_draw_line(canvas, 0, 52, 127, 52);
    canvas_set_font(canvas, FontSecondary);
    if(count == 0) {
        canvas_draw_str(canvas, 2, 61, "Waiting for a sensor...");
    } else {
        char footer[40];
        if(finding) {
            snprintf(footer, sizeof(footer), "Longer bar = closer");
        } else if(app->csv_waiting_count && furi_get_tick() - app->csv_waiting[0].tick > CSV_LATE_MS) {
            snprintf(
                footer,
                sizeof(footer),
                "%lu frames  %u not saved",
                (unsigned long)frames,
                app->csv_waiting_count);
        } else {
            snprintf(
                footer,
                sizeof(footer),
                "%lu frames  %lu saved",
                (unsigned long)frames,
                (unsigned long)app->csv_rows);
        }
        canvas_draw_str(canvas, 2, 61, footer);
    }

    if(blink_on) {
        canvas_draw_disc(canvas, 124, 58, 2);
    }

    furi_mutex_release(app->mutex);
}

static int32_t sin_deg_q8(int32_t deg) {
    static const uint8_t qsin[91] = {
        0,   4,   9,   13,  18,  22,  27,  31,  35,  40,  44,  49,  53,  57,  62,  66,
        70,  75,  79,  83,  87,  91,  96,  100, 104, 108, 112, 116, 120, 124, 127, 131,
        135, 139, 143, 146, 150, 153, 157, 160, 164, 167, 171, 174, 177, 180, 183, 186,
        190, 192, 195, 198, 201, 204, 206, 209, 211, 214, 216, 219, 221, 223, 225, 227,
        229, 231, 233, 235, 236, 238, 240, 241, 243, 244, 245, 246, 247, 248, 249, 250,
        251, 252, 253, 253, 254, 254, 254, 255, 255, 255, 255,
    };
    deg %= 360;
    if(deg < 0) deg += 360;
    if(deg <= 90) return qsin[deg];
    if(deg <= 180) return qsin[180 - deg];
    if(deg <= 270) return -(int32_t)qsin[deg - 180];
    return -(int32_t)qsin[360 - deg];
}

static int32_t cos_deg_q8(int32_t deg) {
    return sin_deg_q8(deg + 90);
}

static int32_t round_q8(int32_t val) {
    return (val + (val >= 0 ? 127 : -127)) / 255;
}

/* Tom Thumb 4x6 (CC0 / U8g2) for compact labels. */
const uint8_t u8g2_font_tom_thumb_4x6_tr[711] =
    "_\0\2\2\2\3\3\4\4\3\6\0\377\5\377\5\0\0\343\1\315\2\252 \5\340\315\0!\6\265\310"
    "\254\0\42\6\213\313$\25#\10\227\310\244\241\206\12$\10\227\310\215\70b\2%\10\227\310d\324F\1"
    "&\10\227\310(\65R\22'\5\251\313\10(\6\266\310\251\62)\10\226\310\304\224\24\0*\6\217\312\244"
    "\16+\7\217\311\245\225\0,\6\212\310)\0-\5\207\312\14.\5\245\310\4/\7\227\310Ve\4\60"
    "\7\227\310-k\1\61\6\226\310\255\6\62\7\227\310\350T\16\63\10\227\310\350\224\27\0\64\10\227\310$"
    "\65b\1\65\10\227\310\214\250\27\0\66\10\227\310\315\221F\0\67\10\227\310\314TF\0\70\10\227\310\214"
    "\64\324\10\71\10\227\310\214\64\342\2:\6\255\311\244\0;\6\222\310e\5<\7\227\310\246\272\0=\6"
    "\217\311\354\1>\7\227\310\344\252\4\77\10\227\310\314\224a\2@\7\227\310UC\13A\10\227\310UC"
    "\251\0B\10\227\310\250\264\322\2C\6\227\310\315ZD\10\227\310\250d-\0E\10\227\310\214\70\342\0"
    "F\10\227\310\214\70b\4G\10\227\310\315\221\222\0H\10\227\310$\65\224\12I\7\227\310\254X\15J"
    "\7\227\310\226\252\2K\10\227\310$\265\222\12L\7\227\310\304\346\0M\10\227\310\244\61\224\12N\10\227"
    "\310\244q\250\0O\7\227\310UV\5P\10\227\310\250\264b\4Q\10\227\310Uj$\1R\10\227\310"
    "\250\64V\1S\7\227\310\355\274\0T\7\227\310\254\330\2U\7\227\310$W\22V\10\227\310$\253L"
    "\0W\10\227\310$\65\206\12X\10\227\310$\325R\1Y\10\227\310$UV\0Z\7\227\310\314T\16"
    "[\7\227\310\214X\16\134\6\217\311\344\2]\7\227\310\314r\4^\5\213\313\65_\5\207\310\14`\6"
    "\212\313\304\0a\7\223\310\310\65\2b\10\227\310D\225\324\2c\6\223\310\315,d\10\227\310\246\245\222"
    "\0e\6\223\310\235\2f\10\227\310\246\264b\2g\10\227\307\35\61%\0h\10\227\310D\225\254\0i"
    "\6\265\310\244\1j\10\233\307f\30U\5k\10\227\310\304\264T\1l\7\227\310\310\326\0m\7\223\310"
    "<R\0n\7\223\310\250d\5o\7\223\310U\252\2p\10\227\307\250\244V\4q\10\227\307-\225d"
    "\0r\6\223\310\315\22s\10\223\310\215\70\22\0t\10\227\310\245\25\243\0u\7\223\310$+\11v\10"
    "\223\310$\65R\2w\7\223\310\244q\4x\7\223\310\244\62\25y\11\227\307$\225dJ\0z\7\223"
    "\310\254\221\6{\7\227\310\251:\12|\6\265\310(\1}\10\227\310\310\234\222\2~\6\213\313\215\4\0"
    "\0\0\4\377\377\0";

static void draw_wind_rose(Canvas* canvas, int32_t cx, int32_t cy, int32_t r, int32_t deg) {
    canvas_draw_circle(canvas, cx, cy, r);

    int32_t s = sin_deg_q8(deg);
    int32_t c = cos_deg_q8(deg);

    int32_t tip_r = r - 3;
    int32_t tail_r = r - 4;
    int32_t tx = cx + round_q8(s * tip_r);
    int32_t ty = cy - round_q8(c * tip_r);
    int32_t bx = cx - round_q8(s * tail_r);
    int32_t by = cy + round_q8(c * tail_r);

    canvas_draw_line(canvas, bx, by, tx, ty);

    for(int32_t side = -1; side <= 1; side += 2) {
        int32_t bdeg = deg + 180 + side * 35;
        int32_t hx = tx + round_q8(sin_deg_q8(bdeg) * 4);
        int32_t hy = ty - round_q8(cos_deg_q8(bdeg) * 4);
        canvas_draw_line(canvas, tx, ty, hx, hy);
    }
}

static void draw_raw(Canvas* canvas, const NetatmoReading* data) {
    /* 10 bytes per line, first 30 bytes: enough to compare frames by eye. */
    for(uint8_t row = 0; row < 3; ++row) {
        char line[24] = "";
        for(uint8_t col = 0; col < 10; ++col) {
            uint8_t index = row * 10 + col;
            if(index >= data->raw_size) break;
            snprintf(line + col * 2, sizeof(line) - col * 2, "%02X", data->raw[index]);
        }
        canvas_draw_str(canvas, 2, 22 + row * 10, line);
    }
}

void draw_detail(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    Sensor sensor = {0};
    bool valid = false;

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0 && app->selected < app->sensor_count) {
        sensor = app->sensors[app->selected];
        valid = sensor.used;
    }
    furi_mutex_release(app->mutex);

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);

    if(!valid) {
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignBottom, "No sensor selected");
        return;
    }

    const NetatmoReading* data = &sensor.data;
    char line[40];
    char age[12];
    char value[24];

    snprintf(line, sizeof(line), "%08lX", (unsigned long)data->id);
    canvas_draw_str(canvas, 2, 10, line);

    format_age(sensor_age(&sensor), line, sizeof(line));
    canvas_set_font(canvas, FontSecondary);
    uint16_t age_width = canvas_string_width(canvas, "88s");
    canvas_draw_str_aligned(
        canvas, 126 - age_width - 4, 10, AlignRight, AlignBottom, netatmo_kind_name(data->kind));
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 0, 13, 127, 13);

    canvas_set_font(canvas, FontKeyboard);

    switch(data->kind) {
    case NetatmoKindIndoor:
        format_temp_hum(data, app->fahrenheit, value, sizeof(value));
        snprintf(line, sizeof(line), "Room: %s", value);
        canvas_draw_str(canvas, 2, 22, line);
        format_age(furi_get_tick() - sensor.last_co2, age, sizeof(age));
        if(sensor.co2_ppm) {
            snprintf(line, sizeof(line), "CO2:  ~%uppm %s", sensor.co2_ppm, age);
        } else if(data->fields & NetatmoFieldCo2) {
            snprintf(line, sizeof(line), "CO2 raw:%lu %s", (unsigned long)data->co2_raw, age);
        } else {
            snprintf(line, sizeof(line), "CO2 raw: waiting");
        }
        canvas_draw_str(canvas, 2, 32, line);
        if(co2_is_high(app, &sensor)) {
            snprintf(value, sizeof(value), "~%uppm", sensor.co2_ppm);
            draw_inverse(canvas, 38, 32, value, ColorBlack);
        }
        break;
    case NetatmoKindOutdoor:
        if(data->fields & NetatmoFieldTemp) {
            format_temp(data, app->fahrenheit, value, sizeof(value));
            snprintf(line, sizeof(line), "Temp: %s", value);
        } else {
            snprintf(line, sizeof(line), "Temp: --");
        }
        canvas_draw_str(canvas, 2, 22, line);
        if(data->fields & NetatmoFieldHumidity) {
            snprintf(line, sizeof(line), "Hum:  %u%%", data->humidity);
        } else {
            snprintf(line, sizeof(line), "Hum:  --");
        }
        canvas_draw_str(canvas, 2, 32, line);
        break;
    case NetatmoKindWind:
        if(data->fields & NetatmoFieldWind) {
            const int32_t rose_cx = 113;
            snprintf(line, sizeof(line), "Wind: %.1fkm/h", (double)data->wind_kmh);
            canvas_draw_str(canvas, 2, 22, line);
            snprintf(line, sizeof(line), "Max:  %.1fkm/h", (double)sensor.wind_max_kmh);
            canvas_draw_str(canvas, 2, 32, line);
            /* The arrow points where the wind blows to, while the label keeps
             * the direction it comes from. */
            draw_wind_rose(canvas, rose_cx, 25, 9, (int32_t)data->wind_dir_deg + 180);
            snprintf(
                line,
                sizeof(line),
                "%s %u",
                wind_dir_cardinal(data->wind_dir_deg),
                data->wind_dir_deg);
            canvas_set_custom_u8g2_font(canvas, u8g2_font_tom_thumb_4x6_tr);
            canvas_draw_str_aligned(canvas, rose_cx, 41, AlignCenter, AlignBottom, line);
            canvas_set_font(canvas, FontKeyboard);
        } else {
            canvas_draw_str(canvas, 2, 22, "Wind: --");
        }
        break;
    case NetatmoKindBase:
        /* The base polls these modules; the value sent with each one is shown
         * as hex because its meaning is not certain. */
        canvas_draw_str(canvas, 2, 22, "Polls modules:");
        for(uint8_t i = 0; i < data->link_count; ++i) {
            snprintf(line, sizeof(line), "%02X", data->links[i].module);
            canvas_draw_str(canvas, 2 + i * 18, 32, line);
            snprintf(line, sizeof(line), "%02X", data->links[i].value);
            canvas_draw_str(canvas, 2 + i * 18, 42, line);
        }
        break;
    case NetatmoKindOther:
        draw_raw(canvas, data);
        break;
    default:
        canvas_draw_str(canvas, 2, 22, "Waiting for a full");
        canvas_draw_str(canvas, 2, 32, "reading (~1 min)");
        break;
    }

    /* What the module sends about itself: battery and its link to the base.  Raw
     * bytes can fill the line above, so the link goes one line lower then. */
    if(data->fields & NetatmoFieldBattery) {
        snprintf(
            line,
            sizeof(line),
            "%u.%02uV",
            data->battery_mv / 1000,
            (data->battery_mv % 1000) / 10);
        canvas_draw_str(canvas, 2, 42, line);
        draw_battery(canvas, 34, 35, netatmo_battery_level(data->kind, data->battery_mv));
    }
    if(data->fields & NetatmoFieldLink) {
        bool raw = data->kind == NetatmoKindOther;
        uint8_t x = raw ? 80 : 54;
        uint8_t y = raw ? 52 : 42;
        format_db(data->link_db, line, sizeof(line));
        canvas_draw_str(canvas, x, y, line);
        draw_link(canvas, x + strlen(line) * 6 + 2, y - 7, netatmo_link_level(data->link_db));
    }

    snprintf(
        line,
        sizeof(line),
        "%s%ddBm",
        data->kind == NetatmoKindOther ? "" : "Flipper: ",
        sensor.rssi);
    canvas_draw_str(canvas, 2, 52, line);

    if(data->fields & NetatmoFieldFirmware) {
        snprintf(
            line,
            sizeof(line),
            "%04X fw%u #%lu",
            data->sync,
            data->firmware,
            (unsigned long)sensor.frames);
    } else {
        snprintf(line, sizeof(line), "%04X #%lu", data->sync, (unsigned long)sensor.frames);
    }
    canvas_draw_str(canvas, 2, 61, line);
}

bool main_input_callback(InputEvent* event, void* context) {
    App* app = context;

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeShort || event->type == InputTypeLong) {
            /* Not at once: that ends the recording. */
            view_dispatcher_switch_to_view(app->dispatcher, ViewIdQuit);
            return true;
        }
        return false;
    }

    if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
        switch(event->key) {
        case InputKeyUp:
            select_previous(app);
            refresh_view(app->view_main);
            return true;
        case InputKeyDown:
            select_next(app);
            refresh_view(app->view_main);
            return true;
        case InputKeyLeft:
            if(previous_list_reading(app)) {
                refresh_view(app->view_main);
            } else if(event->type == InputTypeShort) {
                /* Only a new press: the same key also changes values in there. */
                config_open(app, 0);
            }
            return true;
        case InputKeyRight:
            cycle_list_reading(app);
            refresh_view(app->view_main);
            return true;
        case InputKeyOk: {
            /* Still held after clearing the list: do not open a new sensor. */
            if(event->type != InputTypeShort) return true;
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            bool has_sensors = app->sensor_count > 0;
            furi_mutex_release(app->mutex);
            if(has_sensors) {
                refresh_view(app->view_detail);
                view_dispatcher_switch_to_view(app->dispatcher, ViewIdDetail);
            }
            return true;
        }
        default:
            break;
        }
    } else if(event->type == InputTypeLong && event->key == InputKeyOk) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        bool has_sensors = app->sensor_count > 0;
        furi_mutex_release(app->mutex);
        if(has_sensors) ask_open(app, AskClearList);
        return true;
    }

    return false;
}

bool detail_input_callback(InputEvent* event, void* context) {
    App* app = context;

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeShort || event->type == InputTypeLong) {
            refresh_view(app->view_main);
            view_dispatcher_switch_to_view(app->dispatcher, ViewIdMain);
            return true;
        }
        return false;
    }

    if(event->type == InputTypeShort || event->type == InputTypeRepeat) {
        switch(event->key) {
        case InputKeyUp:
            select_previous(app);
            refresh_view(app->view_detail);
            return true;
        case InputKeyDown:
            select_next(app);
            refresh_view(app->view_detail);
            return true;
        case InputKeyRight:
            if(event->type == InputTypeShort) trend_open(app);
            return true;
        case InputKeyLeft: {
            if(event->type != InputTypeShort) return true;
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            uint32_t id = 0;
            if(app->selected < app->sensor_count) {
                const NetatmoReading* data = &app->sensors[app->selected].data;
                /* A calibrated one is indoor, even before its first full reading. */
                if(data->kind == NetatmoKindIndoor || calibration_find(app, data->id)) {
                    id = data->id;
                }
            }
            furi_mutex_release(app->mutex);
            if(id) calibrate_open(app, id, true);
            return true;
        }
        default:
            break;
        }
    } else if(event->type == InputTypeLong && event->key == InputKeyOk) {
        device_open(app);
        return true;
    }

    return false;
}
