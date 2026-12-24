/*
 * Netatmo Weather Station receiver for Flipper Zero (868.95 MHz).
 *
 * Passively receives the 2-FSK link between a Netatmo base station and its
 * outdoor / indoor / wind modules with the internal CC1101 and shows the values.
 */
#include <furi.h>
#include <furi_hal.h>
#include <datetime/datetime.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/dialog_ex.h>
#include <gui/modules/variable_item_list.h>
#include <flipper_format/flipper_format.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>
#include <stdlib.h>

/* Must come from the SDK: the CC1101 register file is not laid out in
 * ascending MDMCFG order, so hand-written addresses are easy to get wrong. */
#include <cc1101_regs.h>
#include "netatmo_protocol.h"
#include "netatmo_history.h"

#define TAG "NetatmoWeather"

#define CO2_CAL_MAX     8
#define CO2_CAL_DAYS    7 /* CSV files to search for the lowest level */
/* A lowest level above this is no fresh air: about 500 ppm was seen with the
 * window open. */
#define CO2_CAL_MAX_PPM 600
#define SECONDS_PER_DAY (24 * 60 * 60)
#define CO2_CAL_PATH    APP_DATA_PATH("co2.txt")

/* Pieces in which the CSV files are read for the history */
#define HISTORY_PIECE     4096
#define HISTORY_PROBE     400 /* holds one complete line */
#define HISTORY_FILES_MAX 1500

/* Readings that could not be saved yet, e.g. while the file is copied over USB */
#define CSV_WAITING_MAX 32
#define CSV_RETRY_MS    3000
#define CSV_LATE_MS     2000 /* tell the user from then on */

#define CONFIG_PATH    APP_DATA_PATH("config.txt")
#define CONFIG_TYPE    "Netatmo Weather config"
#define CONFIG_VERSION 1
#define CONFIG_TEMP    "Temperature"
#define CONFIG_REGION  "Region"
#define CONFIG_PRUNE   "Prune days"
#define CONFIG_ALERT   "CO2 alert ppm"
#define CONFIG_BEEP    "CO2 beep"

/* CO2 alert levels offered in Config, in ppm */
#define CO2_ALERT_MIN     800
#define CO2_ALERT_MAX     3000
#define CO2_ALERT_STEP    200
#define CO2_ALERT_DEFAULT 1600

#define SENSOR_MAX    24 /* a few stations with their modules */
#define STALE_MS      (10 * 60 * 1000)
#define REFRESH_MS    500
#define BASE_LOST_MS  60000
/* Mark next to the ID after a frame.  It goes at the first refresh after this
 * time, so it shows for 1.5 s (long frames: 2 s) on average. */
#define HEARD_MS      (1500 - REFRESH_MS / 2)
#define HEARD_LONG_MS (2000 - REFRESH_MS / 2)
#define EVENT_FRAME   1

#define FREQUENCY_EU 868950000u
/* Experimental, never tried with a US station.  The FCC filings give 916.0 to
 * 916.9 MHz: 916.0 for normal operation and 916.8 for pairing. */
#define FREQUENCY_US 916000000u

/* Modules talk every ~6 s, and send full readings about every 50 s. */
#define RATE_DWELL_MS   15000 /* nothing heard: try the next bit rate */
#define RATE_CONFIRM_MS 130000 /* short frames only: wait for a full reading */
#define RATE_HOLD_MS    300000 /* full readings received: stay */
#define STREAM_STALL_MS 3000
#define RSSI_HISTORY    6

typedef enum {
    ViewIdMain,
    ViewIdDetail,
    ViewIdConfig,
    ViewIdCalibrate,
    ViewIdPrune,
    ViewIdReport,
    ViewIdTrend,
} ViewId;

typedef enum {
    ConfigItemTemp,
    ConfigItemRegion,
    ConfigItemCalibrate,
    ConfigItemAlert,
    ConfigItemBeep,
    ConfigItemPrune,
    ConfigItemHistory,
} ConfigItem;

typedef enum {
    ListReadingValue = 0,
    ListReadingCo2,
    ListReadingStatus,
    ListReadingLink,
    ListReadingCount,
} ListReading;

typedef struct {
    bool used;
    NetatmoReading data; /* merged from all frame types of this sensor */
    uint16_t co2_ppm; /* 0 = module not calibrated */
    float wind_max_kmh; /* highest value received since the app started */
    int16_t rssi;
    uint32_t last_seen; /* any frame */
    uint32_t last_long; /* frame long enough for a full reading */
    uint32_t last_reading; /* full reading; short status frames do not count */
    uint32_t last_co2;
    uint32_t frames;
} Sensor;

typedef struct {
    NetatmoReading reading;
    int16_t rssi;
} RxFrame;

typedef struct {
    uint32_t id;
    DateTime time;
    uint32_t tick;
    char* line;
} CsvRow;

typedef struct {
    Gui* gui;
    ViewDispatcher* dispatcher;
    View* view_main;
    View* view_detail;
    View* view_report;
    View* view_trend;
    VariableItemList* config_list;
    VariableItem* config_module; /* CO2 calibration: which module */
    VariableItem* config_prune;
    DialogEx* calibrate_dialog;
    DialogEx* prune_dialog;
    NotificationApp* notifications;

    FuriMutex* mutex;
    FuriTimer* timer;
    FuriMessageQueue* rx_queue;

    volatile int32_t last_rssi_dbm;
    volatile bool blink_on;
    volatile uint8_t rate;
    volatile uint32_t rx_restarts;

    FuriThread* rx_thread;
    volatile bool rx_running;
    bool radio_ok;

    /* Used by the receiver thread only. */
    NetatmoStream stream;
    int16_t rssi_history[RSSI_HISTORY];
    uint8_t rssi_pos;
    bool got_frame;
    bool got_full_frame;

    Sensor sensors[SENSOR_MAX];
    uint8_t sensor_count;
    uint8_t selected;
    uint8_t list_reading;
    uint32_t frames_total;
    uint32_t unconfirmed[SENSOR_MAX]; /* IDs received once, not listed yet */
    uint8_t unconfirmed_next; /* entry to overwrite next */

    NetatmoCo2Cal co2_cal[CO2_CAL_MAX];
    uint8_t co2_cal_count;
    uint32_t indoor_ids[SENSOR_MAX + CO2_CAL_MAX]; /* offered for calibration in Config */
    uint8_t indoor_count;
    NetatmoCo2Cal co2_new; /* waits for confirmation; raw 0 = nothing to set */
    bool co2_delete; /* the question is about deleting co2_new.id instead */
    char calibrate_header[16];
    char calibrate_text[96];
    uint8_t prune; /* index in prune_days[] */
    bool prune_pending; /* at the start, see prune_at_start() */
    char prune_header[24];
    char prune_text[96];

    volatile bool region_us;
    volatile bool retune; /* tells the receiver thread that the region changed */
    volatile uint16_t co2_alert; /* ppm, highlighted from this level on */
    bool co2_beep;
    volatile bool fahrenheit; /* on the screen only, the CSV keeps Celsius */

    uint32_t csv_rows; /* written since the app started */
    CsvRow csv_waiting[CSV_WAITING_MAX]; /* oldest first */
    uint8_t csv_waiting_count;
    FuriThread* csv_thread; /* saves them */
    volatile bool csv_running;
    FuriMutex* sd_mutex; /* held while a CSV file is open; taken before `mutex` */

    /* A third thread searches them for the lowest CO2 level of a module. */
    FuriThread* scan_thread;
    volatile bool scan_cancel;
    volatile bool scan_busy;
    bool scan_auto; /* for calibrate_auto(), otherwise for the question */
    uint32_t scan_id;
    uint8_t scan_first; /* days ago */
    uint8_t scan_last;
    uint32_t scan_raw; /* result, 0 = none */

    /* A thread reads the CSV files for the report or the trend. */
    FuriThread* history_thread;
    volatile bool history_cancel;
    volatile bool history_busy;
    NetatmoCo2Cal history_cal[CO2_CAL_MAX]; /* copy for the thread */
    uint8_t history_cal_count;

    NetatmoReport* report; /* only while the screen is open */
    bool report_ready;
    volatile uint16_t report_files;
    volatile uint16_t report_files_done;
    uint8_t report_module;
    bool report_details; /* second page */

    NetatmoTrend* trend; /* shown, only while the screen is open */
    NetatmoTrend* trend_new; /* being loaded */
    uint8_t trend_hours_index;
    uint32_t trend_id; /* what was asked for last */
    uint32_t trend_span;
    uint32_t trend_started;
    volatile bool trend_dirty; /* a new reading of this module was saved */
} App;

/* Data older than this is deleted; 0 = never. */
static const uint8_t prune_days[] = {0, 7, 30, 90, 180};
#define PRUNE_COUNT (sizeof(prune_days) / sizeof(prune_days[0]))

/*
 * Radio settings to try, best first.  The first line was measured on a real
 * station: it is centred 40 kHz above the published frequency, and only a bit
 * clock of 100.8k gets the long runs of zeros in the reading frames across
 * without losing (100.4k) or gaining (101.4k) a bit.  The others are the
 * published figures, which disagree with each other: rtl_433's notes say 97.6,
 * its code samples at 117.6, and an IQ measurement of another station gave 100.
 * The US version is assumed to differ in frequency only.
 */
typedef struct {
    const char* name;
    uint32_t offset; /* Hz above the published frequency */
    uint8_t mdmcfg4; /* RX filter 270 kHz | DRATE_E */
    uint8_t mdmcfg3; /* DRATE_M */
} BitRate;

static const BitRate bit_rates[] = {
    {"100.8k", 40000, 0x6B, 0xFC},
    {"100.0k", 0, 0x6B, 0xF8},
    {"117.6k", 0, 0x6C, 0x29},
    {"97.6k", 0, 0x6B, 0xEC},
};
#define BIT_RATE_COUNT (sizeof(bit_rates) / sizeof(bit_rates[0]))

/*
 * CC1101 register set, 2-FSK, 50 kHz deviation.
 *
 * The sync word differs between stations, so the chip cannot match on it.
 * Sync detection is off and the packet length infinite, so it delivers a
 * continuous bit stream in which netatmo_stream_feed() finds the frames.
 * (Syncing on the 0xAAAA preamble instead was tried on hardware: the start is
 * delayed until a match, and the RSSI register freezes after it.)
 *
 * Register/value pairs, terminated by 0x00, followed by the 8-byte PATABLE.
 */
#define PRESET_MDMCFG4_VALUE 9
#define PRESET_MDMCFG3_VALUE 11
static const uint8_t netatmo_radio_preset[] = {
    CC1101_IOCFG0,
    0x06, // GDO0: sync detected (not used by the app)
    CC1101_FIFOTHR,
    0x47, // ADC retention for RX filters below 325 kHz
    CC1101_PKTCTRL1,
    0x00, // no status bytes, no address check
    CC1101_PKTCTRL0,
    0x02, // infinite length, FIFO mode, no CRC, no whitening
    CC1101_MDMCFG4,
    0x6B, // replaced from bit_rates[]
    CC1101_MDMCFG3,
    0xF8, // replaced from bit_rates[]
    CC1101_FSCTRL1,
    0x06, // IF 152.3 kHz
    CC1101_MDMCFG2,
    0x00, // 2-FSK, no preamble/sync detection
    CC1101_MDMCFG1,
    0x22,
    CC1101_MDMCFG0,
    0x00,
    CC1101_DEVIATN,
    0x50, // deviation 50.8 kHz
    CC1101_MCSM1,
    0x0C, // stay in RX
    CC1101_MCSM0,
    0x18, // autocalibrate on IDLE->RX
    CC1101_FOCCFG,
    0x14, // AFC off: long runs of zeros drag it away from the carrier
    CC1101_BSCFG,
    0x6C, // bit clock recovery, no data rate offset compensation
    CC1101_AGCCTRL2,
    0x07,
    CC1101_AGCCTRL1,
    0x00,
    CC1101_AGCCTRL0,
    0x91, // AGC never frozen: every burst has its own level
    CC1101_WORCTRL,
    0xFB,
    CC1101_FREND1,
    0x56,
    CC1101_FREND0,
    0x10,
    0x00,
    0x00, // end of register list
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00, // PATABLE: the app never transmits
};

/*
 * ViewDispatcher/View passes the view *model* to draw callbacks (input
 * callbacks get view context instead).  The model is therefore a pointer slot
 * holding the App instance; reading the view context in a draw callback would
 * interpret one byte of heap as the whole app state.
 */
static App* app_from_model(void* context) {
    return *(App**)context;
}

static void refresh_view(View* view) {
    with_view_model(view, App * *model, { UNUSED(model); }, true);
}

/* Modules check in every few seconds even when their readings are not received,
 * so a module with readings is judged by the age of those. */
static uint32_t sensor_age(const Sensor* sensor) {
    bool has_reading = sensor->data.fields & NetatmoFieldBattery;
    return furi_get_tick() - (has_reading ? sensor->last_reading : sensor->last_seen);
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

static const char* wind_dir_cardinal(float deg);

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

static void
    format_list_value(const Sensor* sensor, uint8_t mode, bool fahrenheit, char* out, size_t size) {
    const NetatmoReading* data = &sensor->data;
    char text[12];

    switch(mode) {
    case ListReadingCo2:
        if(sensor->co2_ppm) {
            snprintf(out, size, "%uppm", sensor->co2_ppm);
        } else if(data->fields & NetatmoFieldCo2) {
            snprintf(out, size, "raw %lu", (unsigned long)data->co2_raw);
        } else {
            snprintf(out, size, "raw --");
        }
        break;
    case ListReadingStatus:
        snprintf(
            out,
            size,
            "%s%4ddBm",
            !(data->fields & NetatmoFieldBattery)            ? "" :
            netatmo_battery_ok(data->kind, data->battery_mv) ? "OK " :
                                                               "LOW",
            sensor->rssi);
        break;
    case ListReadingLink:
        if(data->fields & NetatmoFieldLink) {
            format_db(data->link_db, text, sizeof(text));
            snprintf(out, size, "lnk %s", text);
        } else {
            snprintf(out, size, "lnk --");
        }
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

static bool co2_is_high(const App* app, const Sensor* sensor) {
    return sensor->co2_ppm && sensor->co2_ppm >= app->co2_alert;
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
static const uint8_t small_percent[] = {0x05, 0x04, 0x02, 0x01, 0x05}; /* 3x5 */

static void draw_sensor_row(
    Canvas* canvas,
    const Sensor* sensor,
    uint8_t y,
    bool selected,
    uint8_t reading_mode,
    bool fahrenheit,
    bool inverse) {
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

    /* The value ends at the right edge, 6 pixels per character.  A smaller
     * percent sign than the font's leaves 3 more pixels on the left. */
    uint8_t value_x = 56 + pad * 6;
    size_t length = strlen(value);
    bool percent = length && value[length - 1] == '%';
    if(percent) {
        value[length - 1] = '\0';
        value_x += 3;
        canvas_draw_xbm(canvas, 119, text_y - 5, 3, 5, small_percent);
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

    uint32_t age = sensor_age(sensor);
    if(reading_mode == ListReadingCo2 && (sensor->data.fields & NetatmoFieldCo2)) {
        age = furi_get_tick() - sensor->last_co2;
    }
    if(age > STALE_MS) {
        canvas_draw_str(canvas, 122, text_y, "!");
    }

    if(selected) {
        canvas_set_color(canvas, ColorBlack);
    }
}

static void draw_main(Canvas* canvas, void* context) {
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
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, title);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, status);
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
                bit_rates[app->rate].name,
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
                list_reading == ListReadingCo2 && co2_is_high(app, &app->sensors[index]));
        }
    }

    canvas_set_color(canvas, ColorBlack);
    canvas_draw_line(canvas, 0, 52, 127, 52);
    canvas_set_font(canvas, FontSecondary);
    if(count == 0) {
        canvas_draw_str(canvas, 2, 61, "Waiting for a sensor...");
    } else {
        char footer[40];
        if(app->csv_waiting_count && furi_get_tick() - app->csv_waiting[0].tick > CSV_LATE_MS) {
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
static const uint8_t u8g2_font_tom_thumb_4x6_tr[711] =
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

static void draw_detail(Canvas* canvas, void* context) {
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

    if(data->fields & NetatmoFieldBattery) {
        snprintf(
            line,
            sizeof(line),
            "Batt: %u.%02uV %s",
            data->battery_mv / 1000,
            (data->battery_mv % 1000) / 10,
            netatmo_battery_ok(data->kind, data->battery_mv) ? "OK" : "LOW");
        canvas_draw_str(canvas, 2, 42, line);
    }

    if(data->fields & NetatmoFieldLink) {
        char level[10];
        format_db(data->link_db, level, sizeof(level));
        snprintf(line, sizeof(line), "%ddBm  link %s", sensor.rssi, level);
    } else {
        snprintf(line, sizeof(line), "%ddBm", sensor.rssi);
    }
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

/* --- Configuration ------------------------------------------------------ */

/* A missing or damaged file leaves the defaults. */
static void config_load(App* app) {
    app->co2_alert = CO2_ALERT_DEFAULT;
    app->co2_beep = true;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    FuriString* text = furi_string_alloc();
    uint32_t version = 0;
    if(flipper_format_file_open_existing(file, CONFIG_PATH) &&
       flipper_format_read_header(file, text, &version) &&
       furi_string_equal_str(text, CONFIG_TYPE) && version == CONFIG_VERSION) {
        if(flipper_format_read_string(file, CONFIG_TEMP, text)) {
            app->fahrenheit = furi_string_equal_str(text, "F");
        }
        flipper_format_rewind(file);
        if(flipper_format_read_string(file, CONFIG_REGION, text)) {
            app->region_us = furi_string_equal_str(text, "US");
        }
        flipper_format_rewind(file);
        uint32_t days = 0;
        if(flipper_format_read_uint32(file, CONFIG_PRUNE, &days, 1)) {
            for(uint8_t i = 0; i < PRUNE_COUNT; ++i) {
                if(prune_days[i] == days) app->prune = i;
            }
        }
        flipper_format_rewind(file);
        uint32_t ppm = 0;
        if(flipper_format_read_uint32(file, CONFIG_ALERT, &ppm, 1) && ppm >= CO2_ALERT_MIN &&
           ppm <= CO2_ALERT_MAX) {
            app->co2_alert = ppm;
        }
        flipper_format_rewind(file);
        bool beep = true;
        if(flipper_format_read_bool(file, CONFIG_BEEP, &beep, 1)) app->co2_beep = beep;
    }
    furi_string_free(text);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
}

static bool config_save(const App* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    uint32_t days = prune_days[app->prune];
    uint32_t ppm = app->co2_alert;
    bool ok =
        flipper_format_file_open_always(file, CONFIG_PATH) &&
        flipper_format_write_header_cstr(file, CONFIG_TYPE, CONFIG_VERSION) &&
        flipper_format_write_string_cstr(file, CONFIG_TEMP, app->fahrenheit ? "F" : "C") &&
        flipper_format_write_string_cstr(file, CONFIG_REGION, app->region_us ? "US" : "EU") &&
        flipper_format_write_uint32(file, CONFIG_PRUNE, &days, 1) &&
        flipper_format_write_uint32(file, CONFIG_ALERT, &ppm, 1) &&
        flipper_format_write_bool(file, CONFIG_BEEP, &app->co2_beep, 1);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void config_temp_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->fahrenheit = variable_item_get_current_value_index(item) == 1;
    variable_item_set_current_value_text(item, app->fahrenheit ? "F" : "C");
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
}

static void config_show_alert(VariableItem* item, uint16_t ppm) {
    char text[8];
    snprintf(text, sizeof(text), "%u", ppm);
    variable_item_set_current_value_text(item, text);
}

static void config_alert_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->co2_alert = CO2_ALERT_MIN + variable_item_get_current_value_index(item) * CO2_ALERT_STEP;
    config_show_alert(item, app->co2_alert);
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
}

static void config_beep_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->co2_beep = variable_item_get_current_value_index(item) == 1;
    variable_item_set_current_value_text(item, app->co2_beep ? "On" : "Off");
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
}

static void config_region_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->region_us = variable_item_get_current_value_index(item) == 1;
    app->retune = true;
    variable_item_set_current_value_text(item, app->region_us ? "US 916" : "EU 868");
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
}

/* --- CO2 calibration ---------------------------------------------------- */

/* Call with app->mutex held. */
static void update_co2(App* app, Sensor* sensor) {
    sensor->co2_ppm = 0;
    if(!(sensor->data.fields & NetatmoFieldCo2)) return;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id == sensor->data.id) {
            sensor->co2_ppm = netatmo_co2_ppm(&app->co2_cal[i], sensor->data.co2_raw);
        }
    }
}

static uint32_t date_today(void) {
    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    return now.year * 10000 + now.month * 100 + now.day;
}

static void format_date(uint32_t date, char* out, size_t size) {
    snprintf(
        out,
        size,
        "%04u-%02u-%02u",
        (unsigned)(date / 10000),
        (unsigned)(date / 100 % 100),
        (unsigned)(date % 100));
}

static bool co2_cal_save(App* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, CO2_CAL_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    for(uint8_t i = 0; ok && i < app->co2_cal_count; ++i) {
        const NetatmoCo2Cal* cal = &app->co2_cal[i];
        char line[64];
        char date[16];
        char checked[16] = "";
        format_date(cal->date, date, sizeof(date));
        if(cal->checked) format_date(cal->checked, checked, sizeof(checked));
        int size = snprintf(
            line,
            sizeof(line),
            "%08lX %lu %u %s%s%s\n",
            (unsigned long)cal->id,
            (unsigned long)cal->raw,
            cal->ppm,
            date,
            *checked ? " " : "",
            checked);
        ok = storage_file_write(file, line, size) == (size_t)size;
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void co2_cal_load(App* app) {
    char* text = malloc(512);
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    size_t size = 0;
    if(storage_file_open(file, CO2_CAL_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        size = storage_file_read(file, text, 511);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    text[size] = '\0';

    app->co2_cal_count = netatmo_co2_cal_parse(text, app->co2_cal, CO2_CAL_MAX);
    free(text);

    /* Older versions stored no date.  Such a calibration counts as made today. */
    bool changed = false;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].date) continue;
        app->co2_cal[i].date = date_today();
        changed = true;
    }
    if(changed && !co2_cal_save(app)) FURI_LOG_E(TAG, "cannot save %s", CO2_CAL_PATH);
}

static void csv_path(const DateTime* day, char* out, size_t size) {
    snprintf(
        out,
        size,
        APP_DATA_PATH("%04u-%02u-%02u.csv"),
        (unsigned)day->year,
        (unsigned)day->month,
        (unsigned)day->day);
}

/* Opening a file that is open elsewhere waits until it is closed.  So that a new
 * reading can be saved meanwhile, the file is only open for one piece at a time. */
static size_t csv_read_piece(
    App* app,
    const char* path,
    uint32_t offset,
    char* out,
    size_t size,
    const volatile bool* cancel) {
    size_t length = 0;
    while(furi_mutex_acquire(app->sd_mutex, 100) != FuriStatusOk) {
        if(*cancel) return 0;
    }
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING) &&
       storage_file_seek(file, offset, true)) {
        length = storage_file_read(file, out, size);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    furi_mutex_release(app->sd_mutex);
    return length;
}

/* Where to start reading for lines from this time on; a bit too early is fine.
 * The lines are in order of time, unless the clock was changed. */
static uint32_t csv_find_time(
    App* app,
    const char* path,
    uint32_t time,
    char* buffer,
    const volatile bool* cancel) {
    FileInfo info = {0};
    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(storage_common_stat(storage, path, &info) != FSE_OK) info.size = 0;
    furi_record_close(RECORD_STORAGE);

    uint32_t low = 0;
    uint32_t high = info.size;
    while(high - low > HISTORY_PIECE && !*cancel) {
        uint32_t middle = low + (high - low) / 2;
        size_t length = csv_read_piece(app, path, middle, buffer, HISTORY_PROBE, cancel);
        buffer[length] = '\0';
        const char* line = strchr(buffer, '\n');
        uint32_t line_time;
        if(line && netatmo_record_time(line + 1, &line_time) && line_time < time) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return low;
}

static void csv_feed(
    App* app,
    const char* path,
    uint32_t start_time,
    const volatile bool* cancel,
    NetatmoLineCallback callback,
    void* context) {
    char* buffer = malloc(HISTORY_PIECE + 1);
    NetatmoLines* lines = malloc(sizeof(NetatmoLines));
    lines->length = 0;
    uint32_t offset = start_time ? csv_find_time(app, path, start_time, buffer, cancel) : 0;
    while(!*cancel) {
        size_t size = csv_read_piece(app, path, offset, buffer, HISTORY_PIECE, cancel);
        netatmo_lines_feed(lines, buffer, size, callback, context);
        offset += size;
        if(size < HISTORY_PIECE) break;
    }
    free(lines);
    free(buffer);
}

typedef struct {
    uint32_t id;
    uint32_t highest;
} RawSearch;

static void raw_line(const char* line, void* context) {
    RawSearch* search = context;
    uint32_t id, raw;
    if(netatmo_csv_co2(line, &id, &raw) && id == search->id && raw > search->highest) {
        search->highest = raw;
    }
}

/* Highest raw CO2 signal, i.e. the lowest CO2 level, of a module in the files from
 * first to last days ago; 0 is today.  0 if there is none. */
static uint32_t csv_highest_raw(App* app, uint32_t id, uint8_t first, uint8_t last) {
    RawSearch search = {.id = id};
    DateTime day;
    furi_hal_rtc_get_datetime(&day);
    uint32_t timestamp = datetime_datetime_to_timestamp(&day);
    for(uint8_t i = first; i <= last && !app->scan_cancel; ++i) {
        char path[48];
        datetime_timestamp_to_datetime(timestamp - i * SECONDS_PER_DAY, &day);
        csv_path(&day, path, sizeof(path));
        csv_feed(app, path, 0, &app->scan_cancel, raw_line, &search);
    }
    return search.highest;
}

static int32_t scan_thread_callback(void* context) {
    App* app = context;
    app->scan_raw = csv_highest_raw(app, app->scan_id, app->scan_first, app->scan_last);
    app->scan_busy = false; /* scan_finish() is next */
    return 0;
}

static void scan_stop(App* app) {
    if(!app->scan_thread) return;
    app->scan_cancel = true;
    furi_thread_join(app->scan_thread);
    furi_thread_free(app->scan_thread);
    app->scan_thread = NULL;
    app->scan_cancel = false;
}

static void scan_start(App* app, uint32_t id, uint8_t first, uint8_t last, bool automatic) {
    scan_stop(app);
    app->scan_id = id;
    app->scan_first = first;
    app->scan_last = last;
    app->scan_auto = automatic;
    app->scan_busy = true;
    app->scan_thread = furi_thread_alloc_ex("NetatmoScan", 3072, scan_thread_callback, app);
    furi_thread_set_priority(app->scan_thread, FuriThreadPriorityLow);
    furi_thread_start(app->scan_thread);
}

/* Take the lowest recent CO2 level of a module as fresh air: the last days in the
 * CSV files, or the current value if that is lower.  Refused if that level is far
 * above fresh air by the current calibration: the room was not aired then.  A
 * new module has nothing to judge by, so the question asks for it. */
static void calibrate_answer(App* app, uint32_t id, uint32_t raw) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const NetatmoReading* data = &app->sensors[i].data;
        if(data->id == id && (data->fields & NetatmoFieldCo2) && data->co2_raw > raw) {
            raw = data->co2_raw;
        }
    }
    furi_mutex_release(app->mutex);

    app->co2_new = (NetatmoCo2Cal){.id = id, .raw = raw, .ppm = NETATMO_FRESH_AIR_PPM};
    uint16_t ppm = 0;
    char last[16] = "never";
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        const NetatmoCo2Cal* cal = &app->co2_cal[i];
        if(cal->id != id) continue;
        ppm = netatmo_co2_ppm(cal, raw);
        format_date(cal->date, last, sizeof(last));
    }

    snprintf(app->calibrate_header, sizeof(app->calibrate_header), "CO2 %08lX", (unsigned long)id);
    bool allowed = raw && ppm <= CO2_CAL_MAX_PPM;
    if(!allowed) app->co2_new.raw = 0;
    if(!raw) {
        snprintf(
            app->calibrate_text,
            sizeof(app->calibrate_text),
            "Calibrated: %s\nNo CO2 value received yet",
            last);
    } else if(!ppm) {
        snprintf(
            app->calibrate_text,
            sizeof(app->calibrate_text),
            "Calibrated: %s\nWas this room well aired\nin the last %u days?",
            last,
            CO2_CAL_DAYS);
    } else {
        snprintf(
            app->calibrate_text,
            sizeof(app->calibrate_text),
            allowed ? "Calibrated: %s\nLowest in %u days: %u ppm\nSet it to %u (fresh air)?" :
                      "Calibrated: %s\nLowest in %u days: %u ppm\nToo high, air the room first",
            last,
            CO2_CAL_DAYS,
            ppm,
            NETATMO_FRESH_AIR_PPM);
    }
    dialog_ex_set_header(
        app->calibrate_dialog, app->calibrate_header, 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(
        app->calibrate_dialog, app->calibrate_text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->calibrate_dialog, "Back");
    dialog_ex_set_right_button_text(app->calibrate_dialog, allowed ? "Set" : NULL);
    dialog_ex_set_center_button_text(app->calibrate_dialog, ppm ? "Delete" : NULL);
}

/* The answer follows when the files have been searched. */
static void calibrate_ask(App* app, uint32_t id) {
    app->co2_new = (NetatmoCo2Cal){.id = id};
    app->co2_delete = false;
    snprintf(app->calibrate_header, sizeof(app->calibrate_header), "CO2 %08lX", (unsigned long)id);
    snprintf(
        app->calibrate_text,
        sizeof(app->calibrate_text),
        "Searching the readings\nof the last %u days...",
        CO2_CAL_DAYS);
    dialog_ex_set_header(
        app->calibrate_dialog, app->calibrate_header, 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(
        app->calibrate_dialog, app->calibrate_text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->calibrate_dialog, "Back");
    dialog_ex_set_center_button_text(app->calibrate_dialog, NULL);
    dialog_ex_set_right_button_text(app->calibrate_dialog, NULL);
    scan_start(app, id, 0, CO2_CAL_DAYS - 1, false);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrate);
}

static int32_t date_to_days(uint32_t date) {
    DateTime day = {
        .year = date / 10000,
        .month = date / 100 % 100,
        .day = date % 100,
    };
    return (int32_t)(datetime_datetime_to_timestamp(&day) / SECONDS_PER_DAY);
}

/* Replace or add the calibration of one module and save it with today's date. */
static bool calibration_store(App* app, NetatmoCo2Cal cal) {
    cal.date = date_today();
    cal.checked = 0;
    bool changed = false;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint8_t index = 0;
    while(index < app->co2_cal_count && app->co2_cal[index].id != cal.id)
        index++;
    if(index < CO2_CAL_MAX) {
        if(index == app->co2_cal_count) app->co2_cal_count++;
        app->co2_cal[index] = cal;
        for(uint8_t i = 0; i < app->sensor_count; ++i) {
            if(app->sensors[i].data.id == cal.id) update_co2(app, &app->sensors[i]);
        }
        changed = true;
    }
    furi_mutex_release(app->mutex);
    return changed && co2_cal_save(app);
}

/* Whether to repeat the calibration of a module: if it is more than CO2_CAL_DAYS
 * days old, once a day.  Returns how many days before today to search, or 0. */
static uint8_t calibrate_due(const App* app, uint32_t id) {
    const NetatmoCo2Cal* cal = app->co2_cal;
    while(cal < app->co2_cal + app->co2_cal_count && cal->id != id)
        cal++;
    if(cal == app->co2_cal + app->co2_cal_count) return 0;

    uint32_t today = date_today();
    if(cal->checked == today) return 0;
    if(date_to_days(today) - date_to_days(cal->date) <= CO2_CAL_DAYS) return 0;
    if(cal->checked) {
        int32_t since = date_to_days(today) - date_to_days(cal->checked);
        /* Negative if the clock was set back: then search everything. */
        if(since > 0 && since < CO2_CAL_DAYS) return since;
    }
    return CO2_CAL_DAYS;
}

/* Repeats a calibration under the same condition as in calibrate_answer().  A
 * failed try is saved with its date, so the next one, a day later at the earliest,
 * only reads the days since then. */
static void calibrate_repeat(App* app, uint32_t id, uint32_t raw) {
    /* It may have been deleted during the search. */
    uint8_t days = calibrate_due(app, id);
    if(!days) return;
    NetatmoCo2Cal* cal = app->co2_cal;
    while(cal->id != id)
        cal++;

    uint16_t ppm = raw ? netatmo_co2_ppm(cal, raw) : 0;
    bool allowed = raw && ppm <= CO2_CAL_MAX_PPM;
    bool saved;
    if(allowed) {
        saved = calibration_store(
            app, (NetatmoCo2Cal){.id = id, .raw = raw, .ppm = NETATMO_FRESH_AIR_PPM});
    } else {
        cal->checked = date_today();
        saved = co2_cal_save(app);
    }
    FURI_LOG_I(
        TAG,
        "%08lX old calibration, lowest in %u new days %u ppm: %s%s",
        (unsigned long)id,
        days,
        ppm,
        allowed ? "recalibrated" : "kept",
        saved ? "" : ", cannot save");
}

/* Called for each CO2 frame.  Today is left out: during an airing the level may
 * still be falling.  If a search is running, the next frame tries again. */
static void calibrate_auto(App* app, uint32_t id) {
    if(app->scan_thread) return;
    uint8_t days = calibrate_due(app, id);
    if(days) scan_start(app, id, 1, days, true);
}

/* Called regularly: uses the result of a finished search. */
static void scan_finish(App* app) {
    if(!app->scan_thread || app->scan_busy) return;
    scan_stop(app);
    if(app->scan_auto) {
        calibrate_repeat(app, app->scan_id, app->scan_raw);
    } else {
        calibrate_answer(app, app->scan_id, app->scan_raw);
    }
}

static void calibrate_set(App* app) {
    bool ok = calibration_store(app, app->co2_new);
    notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
}

static void calibrate_ask_delete(App* app) {
    app->co2_delete = true;
    dialog_ex_set_text(
        app->calibrate_dialog,
        "Delete the calibration?\nWithout it, only the raw\nnumber is shown.",
        64,
        33,
        AlignCenter,
        AlignCenter);
    dialog_ex_set_left_button_text(app->calibrate_dialog, "Cancel");
    dialog_ex_set_center_button_text(app->calibrate_dialog, NULL);
    dialog_ex_set_right_button_text(app->calibrate_dialog, "Delete");
}

static void calibrate_delete(App* app) {
    uint8_t kept = 0;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id != app->co2_new.id) app->co2_cal[kept++] = app->co2_cal[i];
    }
    app->co2_cal_count = kept;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        update_co2(app, &app->sensors[i]);
    }
    furi_mutex_release(app->mutex);
    bool ok = co2_cal_save(app);
    notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
}

static void config_open(App* app);

static void calibrate_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultCenter) {
        /* Asks again, since OK also opened this dialog. */
        if(!app->co2_delete) calibrate_ask_delete(app);
        return;
    }
    if(result == DialogExResultRight) {
        if(app->co2_delete) {
            calibrate_delete(app);
            config_open(app); /* a module that is not heard leaves the choice */
            return;
        }
        if(app->co2_new.raw) calibrate_set(app);
    }
    if(!app->scan_auto) scan_stop(app); /* the answer is no longer needed */
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdConfig);
}

static uint32_t dialog_back(void* context) {
    UNUSED(context);
    return ViewIdConfig;
}

static DialogEx* dialog_alloc(App* app, DialogExResultCallback callback) {
    DialogEx* dialog = dialog_ex_alloc();
    dialog_ex_set_context(dialog, app);
    dialog_ex_set_result_callback(dialog, callback);
    view_set_previous_callback(dialog_ex_get_view(dialog), dialog_back);
    return dialog;
}

/* --- Deleting old data -------------------------------------------------- */

/* False without a date (other files), or if it is in the future: that is kept. */
static bool is_older(uint32_t date, uint8_t days) {
    return date && date_to_days(date_today()) - date_to_days(date) > days;
}

/* CSV files older than this many days: count them, or delete them and return
 * how many could not be deleted.  Other files are never touched. */
static uint32_t prune_csv(uint8_t days, bool delete) {
    uint32_t dates[16];
    uint32_t total = 0;
    uint32_t failed = 0;
    uint8_t found;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* dir = storage_file_alloc(storage);
    do {
        /* Collected first: the folder must not change while it is read. */
        found = 0;
        if(storage_dir_open(dir, STORAGE_APP_DATA_PATH_PREFIX)) {
            FileInfo info;
            char name[32];
            while((!delete || found < COUNT_OF(dates)) &&
                  storage_dir_read(dir, &info, name, sizeof(name))) {
                uint32_t date = netatmo_csv_date(name);
                if(file_info_is_dir(&info) || !is_older(date, days)) continue;
                if(delete) dates[found++] = date;
                total++;
            }
        }
        storage_dir_close(dir);
        for(uint8_t i = 0; i < found; ++i) {
            DateTime day = {
                .year = dates[i] / 10000,
                .month = dates[i] / 100 % 100,
                .day = dates[i] % 100,
            };
            char path[48];
            csv_path(&day, path, sizeof(path));
            if(!storage_simply_remove(storage, path)) failed++;
        }
    } while(found == COUNT_OF(dates) && !failed);
    storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);
    return delete ? failed : total;
}

/* Delete everything older than the setting. */
static bool prune_now(App* app) {
    uint8_t days = prune_days[app->prune];
    if(!days) return true;
    bool ok = prune_csv(days, true) == 0;

    uint8_t kept = 0;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint8_t count = app->co2_cal_count;
    for(uint8_t i = 0; i < count; ++i) {
        if(!is_older(app->co2_cal[i].date, days)) app->co2_cal[kept++] = app->co2_cal[i];
    }
    app->co2_cal_count = kept;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        update_co2(app, &app->sensors[i]);
    }
    furi_mutex_release(app->mutex);
    if(kept != count && !co2_cal_save(app)) ok = false;
    FURI_LOG_I(
        TAG,
        "older than %u days deleted, %u calibrations%s",
        days,
        count - kept,
        ok ? "" : ", error");
    return ok;
}

/* Called regularly after the start of the app until the old data is deleted.  An old
 * calibration first gets the chance to be repeated: with 7 days it would otherwise
 * be deleted before that is due. */
static void prune_at_start(App* app) {
    /* A file being read cannot be deleted. */
    if(!app->prune_pending || app->scan_thread || app->history_busy) return;
    uint8_t days = prune_days[app->prune];
    for(uint8_t i = 0; days && i < app->co2_cal_count; ++i) {
        if(!is_older(app->co2_cal[i].date, days)) continue;
        calibrate_auto(app, app->co2_cal[i].id);
        if(app->scan_thread) return; /* goes on after this search */
    }
    app->prune_pending = false;
    if(!prune_now(app)) notification_message(app->notifications, &sequence_error);
}

/* A question mark means that the shown value is not set yet. */
static void prune_show(App* app) {
    uint8_t index = variable_item_get_current_value_index(app->config_prune);
    char text[12] = "Never";
    if(prune_days[index]) {
        snprintf(text, sizeof(text), "%u d%s", prune_days[index], index == app->prune ? "" : "?");
    }
    variable_item_set_current_value_text(app->config_prune, text);
}

static void prune_reset(App* app) {
    variable_item_set_current_value_index(app->config_prune, app->prune);
    prune_show(app);
}

/* "Never" deletes nothing and is set at once.  The others wait for OK, since
 * Left/Right passes through shorter times on the way to longer ones. */
static void prune_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    if(variable_item_get_current_value_index(item) == 0 && app->prune) {
        app->prune = 0;
        if(!config_save(app)) notification_message(app->notifications, &sequence_error);
    }
    prune_show(app);
}

static void prune_ask(App* app) {
    uint8_t index = variable_item_get_current_value_index(app->config_prune);
    if(index == app->prune) return;
    uint8_t days = prune_days[index];
    uint32_t files = prune_csv(days, false);
    uint8_t cals = 0;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(is_older(app->co2_cal[i].date, days)) cals++;
    }
    snprintf(app->prune_header, sizeof(app->prune_header), "Older than %u days", days);
    snprintf(
        app->prune_text,
        sizeof(app->prune_text),
        "CSV files: %lu\nCO2 calibrations: %u\nDelete now and at each start?",
        (unsigned long)files,
        cals);
    dialog_ex_set_header(app->prune_dialog, app->prune_header, 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(app->prune_dialog, app->prune_text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->prune_dialog, "Cancel");
    dialog_ex_set_right_button_text(app->prune_dialog, "Delete");
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdPrune);
}

static void prune_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultRight) {
        app->prune = variable_item_get_current_value_index(app->config_prune);
        bool ok = config_save(app);
        scan_stop(app); /* a file being read cannot be deleted */
        if(!prune_now(app)) ok = false;
        notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
    } else if(result != DialogExResultLeft) {
        return;
    }
    prune_reset(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdConfig);
}

/* --- History: report and trend ------------------------------------------- */

static void report_line(const char* line, void* context) {
    App* app = context;
    NetatmoRecord record;
    if(!netatmo_record_parse(line, &record)) return;
    netatmo_record_calibrate(&record, app->history_cal, app->history_cal_count);
    netatmo_report_add(app->report, &record);
}

static void history_report(App* app) {
    uint32_t* dates = malloc(HISTORY_FILES_MAX * sizeof(uint32_t));
    uint16_t count = 0;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* dir = storage_file_alloc(storage);
    if(storage_dir_open(dir, STORAGE_APP_DATA_PATH_PREFIX)) {
        FileInfo info;
        char name[32];
        while(count < HISTORY_FILES_MAX && storage_dir_read(dir, &info, name, sizeof(name))) {
            uint32_t date = netatmo_csv_date(name);
            if(date && !file_info_is_dir(&info)) dates[count++] = date;
        }
    }
    storage_dir_close(dir);
    storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);

    app->report_files = count;
    for(uint16_t i = 0; i < count && !app->history_cancel; ++i) {
        DateTime day = {
            .year = dates[i] / 10000,
            .month = dates[i] / 100 % 100,
            .day = dates[i] % 100,
        };
        char path[48];
        csv_path(&day, path, sizeof(path));
        csv_feed(app, path, 0, &app->history_cancel, report_line, app);
        app->report_files_done = i + 1;
    }
    free(dates);
    netatmo_report_finish(app->report);
    if(app->history_cancel) return;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->report_ready = true;
    furi_mutex_release(app->mutex);
    refresh_view(app->view_report);
}

static void trend_line(const char* line, void* context) {
    App* app = context;
    NetatmoRecord record;
    if(!netatmo_record_parse(line, &record) || record.id != app->trend_new->id) return;
    netatmo_record_calibrate(&record, app->history_cal, app->history_cal_count);
    netatmo_trend_add(app->trend_new, &record);
}

static void history_trend(App* app) {
    uint32_t start = app->trend_new->start;
    uint32_t end = start + app->trend_new->span - 1;
    for(uint32_t day = start / SECONDS_PER_DAY; day <= end / SECONDS_PER_DAY; ++day) {
        char date[20];
        char path[48];
        netatmo_time_format(day * SECONDS_PER_DAY, date, sizeof(date));
        snprintf(path, sizeof(path), APP_DATA_PATH("%.10s.csv"), date);
        csv_feed(app, path, start, &app->history_cancel, trend_line, app);
    }
    if(app->history_cancel) return;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    NetatmoTrend* shown = app->trend;
    app->trend = app->trend_new;
    app->trend_new = shown;
    furi_mutex_release(app->mutex);
    refresh_view(app->view_trend);
}

static int32_t history_thread_callback(void* context) {
    App* app = context;
    uint32_t start = furi_get_tick();
    if(app->report) {
        history_report(app);
    } else {
        history_trend(app);
    }
    FURI_LOG_I(
        TAG,
        "history %s in %lu ms%s",
        app->report ? "report" : "trend",
        (unsigned long)(furi_get_tick() - start),
        app->history_cancel ? ", cancelled" : "");
    app->history_busy = false;
    return 0;
}

/* Waits for the piece being read at most. */
static void history_stop(App* app) {
    if(!app->history_thread) return;
    app->history_cancel = true;
    furi_thread_join(app->history_thread);
    furi_thread_free(app->history_thread);
    app->history_thread = NULL;
    app->history_cancel = false;
}

/* Builds app->report if there is one, otherwise app->trend_new. */
static void history_start(App* app) {
    memcpy(app->history_cal, app->co2_cal, sizeof(app->history_cal));
    app->history_cal_count = app->co2_cal_count;
    app->history_busy = true;
    app->history_thread =
        furi_thread_alloc_ex("NetatmoHistory", 3072, history_thread_callback, app);
    furi_thread_set_priority(app->history_thread, FuriThreadPriorityLow);
    furi_thread_start(app->history_thread);
}

static void format_metric(
    NetatmoMetric metric,
    int32_t tenths,
    bool fahrenheit,
    bool whole,
    char* out,
    size_t size) {
    if(metric == NetatmoMetricTemp && fahrenheit) tenths = netatmo_tenths_fahrenheit(tenths);
    if(whole || metric == NetatmoMetricCo2 || metric == NetatmoMetricHumidity) {
        snprintf(out, size, "%ld", (long)netatmo_tenths_round(tenths));
        return;
    }
    uint32_t value = tenths < 0 ? -tenths : tenths;
    snprintf(
        out,
        size,
        "%s%lu.%lu",
        tenths < 0 ? "-" : "",
        (unsigned long)(value / 10),
        (unsigned long)(value % 10));
}

/* --- Report screen --- */

static void report_open(App* app) {
    history_stop(app);
    NetatmoReport* report = malloc(sizeof(NetatmoReport));
    memset(report, 0, sizeof(NetatmoReport));
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->report = report;
    app->report_ready = false;
    app->report_files = 0;
    app->report_files_done = 0;
    app->report_module = 0;
    app->report_details = false;
    furi_mutex_release(app->mutex);
    history_start(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdReport);
}

static void report_close(App* app) {
    history_stop(app);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    NetatmoReport* report = app->report;
    app->report = NULL;
    furi_mutex_release(app->mutex);
    free(report);
}

/* Second page: the signal, and the calibration of a CO2 module */
static void
    draw_report_details(Canvas* canvas, const App* app, const NetatmoReportModule* module) {
    char line[40];
    if(module->strongest) {
        snprintf(line, sizeof(line), "Strongest signal: %d dBm", module->strongest);
    } else {
        snprintf(line, sizeof(line), "Strongest signal: unknown");
    }
    canvas_draw_str(canvas, 2, 22, line);
    if(module->kind != NetatmoKindIndoor) return;

    const NetatmoCo2Cal* cal = NULL;
    for(uint8_t i = 0; i < app->history_cal_count; ++i) {
        if(app->history_cal[i].id == module->id) cal = &app->history_cal[i];
    }
    if(!cal) {
        canvas_draw_str(canvas, 2, 34, "CO2 is not calibrated.");
        canvas_draw_str(canvas, 2, 44, "There are no ppm values yet.");
        canvas_draw_str(canvas, 2, 54, "See CO2 calib. in Config.");
        return;
    }
    char date[20];
    format_date(cal->date, date, sizeof(date));
    snprintf(line, sizeof(line), "CO2 calibrated: %s", date);
    canvas_draw_str(canvas, 2, 30, line);
    snprintf(
        line,
        sizeof(line),
        "Reference: %u ppm%s",
        cal->ppm,
        cal->ppm == NETATMO_FRESH_AIR_PPM ? " (fresh air)" : "");
    canvas_draw_str(canvas, 2, 38, line);
    snprintf(line, sizeof(line), "at raw value: %lu", (unsigned long)cal->raw);
    canvas_draw_str(canvas, 2, 46, line);
    /* calibrate_auto() waits until it is more than CO2_CAL_DAYS days old. */
    uint32_t due = netatmo_time(
        cal->date / 10000, cal->date / 100 % 100, cal->date % 100 + CO2_CAL_DAYS + 1, 0, 0, 0);
    netatmo_time_format(due, date, sizeof(date));
    snprintf(line, sizeof(line), "Automatic from: %.10s", date);
    canvas_draw_str(canvas, 2, 54, line);
    if(cal->checked) {
        format_date(cal->checked, date, sizeof(date));
    } else {
        snprintf(date, sizeof(date), "none");
    }
    snprintf(line, sizeof(line), "Last failed try: %s", date);
    canvas_draw_str(canvas, 2, 62, line);
}

static void draw_report_values(Canvas* canvas, const App* app, const NetatmoReportModule* module) {
    char line[40];
    char time[20];
    netatmo_time_format(module->first, time, sizeof(time));
    snprintf(line, sizeof(line), "First: %s", time);
    canvas_draw_str(canvas, 2, 22, line);
    netatmo_time_format(module->last, time, sizeof(time));
    snprintf(line, sizeof(line), "Last: %s", time);
    canvas_draw_str(canvas, 2, 30, line);
    snprintf(line, sizeof(line), "%lu rec.", (unsigned long)module->records);
    canvas_draw_str(canvas, 2, 38, line);

    static const char* const labels[] = {"Temp C", "CO2 ppm", "Hum %", "Wind km/h"};
    uint8_t y = 38;
    for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
        const NetatmoStats* stats = &module->stats[i];
        if(!stats->count) continue;
        if(y == 38) {
            canvas_draw_str_aligned(canvas, 74, 38, AlignRight, AlignBottom, "min");
            canvas_draw_str_aligned(canvas, 100, 38, AlignRight, AlignBottom, "avg");
            canvas_draw_str_aligned(canvas, 126, 38, AlignRight, AlignBottom, "max");
        }
        y += 8;
        bool fahrenheit = app->fahrenheit;
        canvas_draw_str(canvas, 2, y, i == NetatmoMetricTemp && fahrenheit ? "Temp F" : labels[i]);
        const int32_t values[] = {stats->min, netatmo_stats_average(stats), stats->max};
        for(uint8_t k = 0; k < 3; ++k) {
            format_metric(i, values[k], fahrenheit, false, line, sizeof(line));
            canvas_draw_str_aligned(canvas, 74 + k * 26, y, AlignRight, AlignBottom, line);
        }
    }
}

static void draw_report(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    const NetatmoReport* report = app->report;
    char line[24];
    if(!report) {
        /* just closed */
    } else if(!app->report_ready) {
        uint16_t files = app->report_files;
        uint16_t done = app->report_files_done;
        canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignBottom, "Reading history...");
        canvas_set_font(canvas, FontSecondary);
        snprintf(line, sizeof(line), "%u of %u days", done, files);
        canvas_draw_str_aligned(canvas, 64, 37, AlignCenter, AlignBottom, line);
        canvas_draw_frame(canvas, 14, 43, 100, 7);
        if(files) canvas_draw_box(canvas, 14, 43, 100 * done / files, 7);
    } else if(!report->count) {
        canvas_draw_str_aligned(canvas, 64, 36, AlignCenter, AlignBottom, "No saved readings");
    } else {
        const NetatmoReportModule* module = &report->modules[app->report_module];
        snprintf(line, sizeof(line), "%08lX", (unsigned long)module->id);
        canvas_draw_str(canvas, 2, 10, line);
        canvas_set_font(canvas, FontSecondary);
        snprintf(
            line,
            sizeof(line),
            "%s %u/%u%s%s",
            netatmo_kind_name(module->kind),
            app->report_module + 1,
            report->count,
            report->full ? "+" : "",
            app->report_details ? " <" : " >");
        canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, line);
        canvas_draw_line(canvas, 0, 13, 127, 13);
        if(app->report_details) {
            draw_report_details(canvas, app, module);
        } else {
            draw_report_values(canvas, app, module);
        }
    }
    furi_mutex_release(app->mutex);
}

static bool report_input_callback(InputEvent* event, void* context) {
    App* app = context;
    if(event->key == InputKeyBack) {
        if(event->type != InputTypeShort && event->type != InputTypeLong) return false;
        view_dispatcher_switch_to_view(app->dispatcher, ViewIdConfig);
        report_close(app);
        return true;
    }
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint8_t count = app->report && app->report_ready ? app->report->count : 0;
    if(count) {
        if(event->key == InputKeyUp) app->report_module = (app->report_module + count - 1) % count;
        if(event->key == InputKeyDown) app->report_module = (app->report_module + 1) % count;
        if(event->key == InputKeyLeft) app->report_details = false;
        if(event->key == InputKeyRight) app->report_details = true;
    }
    furi_mutex_release(app->mutex);
    refresh_view(app->view_report);
    return true;
}

/* --- Trend screen --- */

static const uint8_t trend_hours[] = {1, 3, 6, 12, 24};

/* (Re)load the selected module if it or the time span changed, soon after a new
 * reading of it was saved, or if the graph can move on by a column. */
static void trend_update(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t id = app->sensor_count ? app->sensors[app->selected].data.id : 0;
    furi_mutex_release(app->mutex);
    uint32_t span = trend_hours[app->trend_hours_index] * 3600;
    if(id == app->trend_id && span == app->trend_span) {
        uint32_t interval = span / NETATMO_TREND_COLUMNS;
        if(interval < 30) interval = 30;
        if(app->trend_dirty) interval = 10;
        if(app->history_busy || furi_get_tick() - app->trend_started < interval * 1000) return;
    }
    history_stop(app);
    app->trend_id = id;
    app->trend_span = span;
    app->trend_started = furi_get_tick();
    app->trend_dirty = false;
    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    uint32_t time = netatmo_time(now.year, now.month, now.day, now.hour, now.minute, now.second);
    netatmo_trend_init(app->trend_new, id, time + 1 - span, span);
    history_start(app);
}

static void trend_open(App* app) {
    NetatmoTrend* trends[2];
    for(uint8_t i = 0; i < 2; ++i) {
        trends[i] = malloc(sizeof(NetatmoTrend));
        netatmo_trend_init(trends[i], 0, 0, 1);
    }
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->trend = trends[0];
    app->trend_new = trends[1];
    furi_mutex_release(app->mutex);
    app->trend_span = 0; /* loads at once */
    trend_update(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdTrend);
}

static void trend_close(App* app) {
    history_stop(app);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    NetatmoTrend* trends[] = {app->trend, app->trend_new};
    app->trend = NULL;
    app->trend_new = NULL;
    furi_mutex_release(app->mutex);
    free(trends[0]);
    free(trends[1]);
}

static void tick_event_callback(void* context) {
    App* app = context;
    scan_finish(app);
    prune_at_start(app);
    if(app->trend) trend_update(app);
}

/* One value: the graph on the left, the numbers on the right */
static void draw_trend_metric(
    Canvas* canvas,
    const NetatmoTrend* trend,
    NetatmoMetric metric,
    uint8_t top,
    uint8_t height,
    bool inverse,
    bool fahrenheit) {
    static const char* const units[] = {"C", "ppm", "%", "km/h"};
    /* Smallest range, in tenths, that fills the height: noise should look flat. */
    static const int16_t min_range[] = {10, 1000, 40, 50};
    const NetatmoTrendMetric* data = &trend->metrics[metric];

    canvas_set_color(canvas, ColorBlack);
    if(inverse) {
        canvas_draw_box(canvas, 0, top, 128, height);
        canvas_set_color(canvas, ColorWhite);
    }

    int32_t low = data->stats.min;
    int32_t range = data->stats.max - low;
    if(range < min_range[metric]) {
        low -= (min_range[metric] - range) / 2;
        range = min_range[metric];
    }
    uint8_t graph_height = height - 4;
    uint8_t max_gap = netatmo_trend_max_gap(trend);
    int16_t last_x = -1;
    int16_t last_y = 0;
    for(uint8_t x = 0; x < NETATMO_TREND_COLUMNS; ++x) {
        int32_t value;
        if(!netatmo_trend_column(data, x, &value)) continue;
        int16_t y = top + 2 + graph_height - 1 - (value - low) * (graph_height - 1) / range;
        if(last_x < 0) {
            canvas_draw_dot(canvas, x, y);
        } else if(x - last_x <= max_gap) {
            canvas_draw_line(canvas, last_x, last_y, x, y);
        } else {
            /* Nothing received for a while: dots in between */
            int16_t dx = x - last_x;
            int16_t dy = y - last_y;
            int16_t length = MAX(dx, abs(dy));
            for(int16_t i = 3; i < length; i += 3) {
                canvas_draw_dot(canvas, last_x + dx * i / length, last_y + dy * i / length);
            }
            canvas_draw_dot(canvas, x, y);
        }
        last_x = x;
        last_y = y;
    }

    char lowest[16];
    char highest[16];
    char text[36];
    /* Too wide, e.g. -12.3/-10.1: without decimals */
    for(uint8_t whole = 0; whole < 2; ++whole) {
        format_metric(metric, data->stats.min, fahrenheit, whole, lowest, sizeof(lowest));
        format_metric(metric, data->stats.max, fahrenheit, whole, highest, sizeof(highest));
        if(strlen(lowest) + strlen(highest) <= 8) break;
    }
    snprintf(text, sizeof(text), "%s/%s", lowest, highest);
    canvas_set_custom_u8g2_font(canvas, u8g2_font_tom_thumb_4x6_tr);
    canvas_draw_str_aligned(canvas, 127, top + 6, AlignRight, AlignBottom, text);

    /* The latest value with a small unit; the low humidity graph is just high
     * enough for both lines. */
    const char* unit = metric == NetatmoMetricTemp && fahrenheit ? "F" : units[metric];
    uint8_t y = top + MIN(height, 15);
    canvas_draw_str_aligned(canvas, 127, y, AlignRight, AlignBottom, unit);
    uint8_t unit_width = canvas_string_width(canvas, unit);
    format_metric(metric, data->last, fahrenheit, false, text, sizeof(text));
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126 - unit_width, y, AlignRight, AlignBottom, text);
    canvas_set_color(canvas, ColorBlack);
}

static void draw_trend(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    const NetatmoTrend* trend = app->trend;
    if(trend && !app->sensor_count) {
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignBottom, "No sensor selected");
    } else if(trend) {
        const NetatmoReading* data = &app->sensors[app->selected].data;
        uint8_t hours = trend_hours[app->trend_hours_index];
        char line[24];
        snprintf(line, sizeof(line), "%08lX", (unsigned long)data->id);
        canvas_draw_str(canvas, 2, 10, line);
        canvas_set_font(canvas, FontSecondary);
        snprintf(line, sizeof(line), "%s  %uh", netatmo_kind_name(data->kind), hours);
        canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, line);
        canvas_draw_line(canvas, 0, 13, 127, 13);

        uint8_t count = 0;
        for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
            if(trend->metrics[i].stats.count) count++;
        }
        if(trend->id != data->id || trend->span != hours * 3600u) {
            canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignBottom, "Reading...");
        } else if(!count) {
            snprintf(line, sizeof(line), "No values in %u h", hours);
            canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignBottom, line);
        } else {
            /* Every other graph is inverse, which separates them.  Humidity gets
             * a low one if there are others. */
            uint8_t total = 50;
            uint8_t humidity_height = total;
            if(count > 1 && trend->metrics[NetatmoMetricHumidity].stats.count) {
                humidity_height = 14;
                total -= humidity_height;
                count--;
            }
            uint8_t top = 14;
            bool inverse = true;
            for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
                if(!trend->metrics[i].stats.count) continue;
                uint8_t height = i == NetatmoMetricHumidity ? humidity_height : total / count;
                draw_trend_metric(canvas, trend, i, top, height, inverse, app->fahrenheit);
                top += height;
                inverse = !inverse;
            }
        }
    }
    furi_mutex_release(app->mutex);
}

/* --- Config screen ------------------------------------------------------ */

static void config_show_module(App* app) {
    char text[8] = "none";
    if(app->indoor_count) {
        /* The last six digits: all eight do not fit between the arrows. */
        uint8_t index = variable_item_get_current_value_index(app->config_module);
        snprintf(text, sizeof(text), "%06lX", (unsigned long)(app->indoor_ids[index] & 0xFFFFFF));
    }
    variable_item_set_current_value_text(app->config_module, text);
}

static void config_module_changed(VariableItem* item) {
    config_show_module(variable_item_get_context(item));
}

static void config_enter(void* context, uint32_t index) {
    App* app = context;
    if(index == ConfigItemPrune) prune_ask(app);
    if(index == ConfigItemHistory) report_open(app);
    if(index != ConfigItemCalibrate) return;
    if(app->indoor_count) {
        calibrate_ask(
            app, app->indoor_ids[variable_item_get_current_value_index(app->config_module)]);
    } else {
        notification_message(app->notifications, &sequence_error);
    }
}

/* Offers the indoor modules in the list, starting at the selected one, and other
 * calibrated ones, so that their calibration can be deleted. */
static void config_open(App* app) {
    uint8_t current = 0;
    app->indoor_count = 0;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        if(app->sensors[i].data.kind != NetatmoKindIndoor) continue;
        if(i == app->selected) current = app->indoor_count;
        app->indoor_ids[app->indoor_count++] = app->sensors[i].data.id;
    }
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        uint8_t j = 0;
        while(j < app->indoor_count && app->indoor_ids[j] != app->co2_cal[i].id)
            j++;
        if(j == app->indoor_count) app->indoor_ids[app->indoor_count++] = app->co2_cal[i].id;
    }
    furi_mutex_release(app->mutex);
    variable_item_set_values_count(app->config_module, app->indoor_count ? app->indoor_count : 1);
    variable_item_set_current_value_index(app->config_module, current);
    config_show_module(app);
    prune_reset(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdConfig);
}

static uint32_t config_back(void* context) {
    UNUSED(context);
    return ViewIdMain;
}

static VariableItemList* config_list_alloc(App* app) {
    VariableItemList* list = variable_item_list_alloc();
    VariableItem* item = variable_item_list_add(list, "Temperature", 2, config_temp_changed, app);
    variable_item_set_current_value_index(item, app->fahrenheit ? 1 : 0);
    variable_item_set_current_value_text(item, app->fahrenheit ? "F" : "C");
    item = variable_item_list_add(list, "Frequency", 2, config_region_changed, app);
    variable_item_set_current_value_index(item, app->region_us ? 1 : 0);
    variable_item_set_current_value_text(item, app->region_us ? "US 916" : "EU 868");
    app->config_module = variable_item_list_add(list, "CO2 calib.", 1, config_module_changed, app);
    item = variable_item_list_add(
        list,
        "CO2 alert ppm",
        (CO2_ALERT_MAX - CO2_ALERT_MIN) / CO2_ALERT_STEP + 1,
        config_alert_changed,
        app);
    variable_item_set_current_value_index(item, (app->co2_alert - CO2_ALERT_MIN) / CO2_ALERT_STEP);
    config_show_alert(item, app->co2_alert);
    item = variable_item_list_add(list, "CO2 beep", 2, config_beep_changed, app);
    variable_item_set_current_value_index(item, app->co2_beep ? 1 : 0);
    variable_item_set_current_value_text(item, app->co2_beep ? "On" : "Off");
    app->config_prune =
        variable_item_list_add(list, "Delete after", PRUNE_COUNT, prune_changed, app);
    prune_reset(app);
    item = variable_item_list_add(list, "History report", 1, NULL, app);
    variable_item_set_current_value_text(item, "OK");
    variable_item_list_set_enter_callback(list, config_enter, app);
    view_set_previous_callback(variable_item_list_get_view(list), config_back);
    return list;
}

/* The caller holds the mutex.  The same device stays selected, unless it is the
 * one removed. */
static void remove_sensor_at(App* app, uint8_t index) {
    for(uint8_t i = index; i + 1 < app->sensor_count; ++i) {
        app->sensors[i] = app->sensors[i + 1];
    }
    app->sensor_count--;
    memset(&app->sensors[app->sensor_count], 0, sizeof(Sensor));
    if(app->selected > index) app->selected--;
    if(app->selected >= app->sensor_count) {
        app->selected = app->sensor_count ? app->sensor_count - 1 : 0;
    }
}

/* The device not heard for longest, except the selected one, whose detail page
 * may be open. */
static uint8_t oldest_sensor(const App* app) {
    uint32_t now = furi_get_tick();
    uint32_t oldest_age = 0;
    uint8_t oldest = app->selected ? 0 : 1;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        uint32_t age = now - app->sensors[i].last_seen;
        if(i != app->selected && age > oldest_age) {
            oldest = i;
            oldest_age = age;
        }
    }
    return oldest;
}

/* True if the ID was received before; otherwise it is remembered.  There is
 * room for as many IDs as devices, since they take turns on the air. */
static bool confirm_id(App* app, uint32_t id) {
    if(!id) return false; /* marks a free entry, and no device has it */
    for(uint8_t i = 0; i < SENSOR_MAX; ++i) {
        if(app->unconfirmed[i] == id) {
            app->unconfirmed[i] = 0;
            return true;
        }
    }
    app->unconfirmed[app->unconfirmed_next] = id;
    app->unconfirmed_next = (uint8_t)((app->unconfirmed_next + 1) % SENSOR_MAX);
    return false;
}

static bool apply_frame(App* app, const RxFrame* frame) {
    const NetatmoReading* in = &frame->reading;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    Sensor* sensor = NULL;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        if(app->sensors[i].data.id == in->id) {
            sensor = &app->sensors[i];
            break;
        }
    }
    bool is_new = (sensor == NULL);
    if(is_new) {
        /* Now and then, noise passes the 16-bit CRC by chance.  A full reading
         * has had its values checked; any other frame only gets its device
         * listed when the same ID is received a second time. */
        if(!(in->fields & NetatmoFieldBattery) && !confirm_id(app, in->id)) {
            furi_mutex_release(app->mutex);
            return false;
        }
        if(app->sensor_count >= SENSOR_MAX) remove_sensor_at(app, oldest_sensor(app));
        const NetatmoReading* list[SENSOR_MAX];
        for(uint8_t i = 0; i < app->sensor_count; ++i)
            list[i] = &app->sensors[i].data;
        uint8_t pos = netatmo_list_position(list, app->sensor_count, in);
        for(uint8_t i = app->sensor_count; i > pos; --i)
            app->sensors[i] = app->sensors[i - 1];
        /* Keep the same device selected, also on its open detail page. */
        if(app->sensor_count > 0 && pos <= app->selected) app->selected++;
        app->sensor_count++;
        sensor = &app->sensors[pos];
        memset(sensor, 0, sizeof(Sensor));
        sensor->used = true;
        sensor->data = *in;
    } else if(
        in->kind == NetatmoKindModule ||
        (in->kind == NetatmoKindOther && sensor->data.kind != NetatmoKindModule &&
         sensor->data.kind != NetatmoKindOther)) {
        /* Status or undocumented frame: keep the readings already decoded. */
        if(in->fields & NetatmoFieldLink) {
            sensor->data.link_db = in->link_db;
            sensor->data.fields |= NetatmoFieldLink;
        }
        sensor->data.sync = in->sync;
    } else {
        uint32_t co2_raw = sensor->data.co2_raw;
        uint8_t had_co2 = sensor->data.fields & NetatmoFieldCo2;
        sensor->data = *in;
        if(had_co2 && !(in->fields & NetatmoFieldCo2)) {
            /* CO2 is only part of a rare frame: keep the last value. */
            sensor->data.co2_raw = co2_raw;
            sensor->data.fields |= NetatmoFieldCo2;
        }
    }

    update_co2(app, sensor);
    if((in->fields & NetatmoFieldWind) && in->wind_kmh > sensor->wind_max_kmh) {
        sensor->wind_max_kmh = in->wind_kmh;
    }
    /* A short burst lasts about 1 ms and can fall between two RSSI samples, so
     * a sudden drop is followed slowly. */
    sensor->rssi = (!is_new && frame->rssi < sensor->rssi - 2) ? sensor->rssi - 2 : frame->rssi;
    sensor->last_seen = furi_get_tick();
    if(in->raw[0] >= NETATMO_LEN_TEMP_HUM) sensor->last_long = sensor->last_seen;
    if(in->fields & NetatmoFieldBattery) sensor->last_reading = sensor->last_seen;
    if(in->fields & NetatmoFieldCo2) sensor->last_co2 = sensor->last_seen;
    sensor->frames++;
    app->frames_total++;

    furi_mutex_release(app->mutex);
    return is_new;
}

/* The system volume applies. */
static const NotificationSequence sequence_co2_beep = {
    &message_note_c7,
    &message_delay_100,
    &message_sound_off,
    NULL,
};

/* Called for each CO2 frame: beeps if the level is high. */
static void co2_alarm(App* app, uint32_t id) {
    uint16_t ppm = 0;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(sensor->data.id == id && co2_is_high(app, sensor)) ppm = sensor->co2_ppm;
    }
    furi_mutex_release(app->mutex);
    if(!ppm || !app->co2_beep) return;
    FURI_LOG_I(TAG, "%08lX high CO2: %u ppm, beep", (unsigned long)id, ppm);
    notification_message(app->notifications, &sequence_co2_beep);
}

/* The file is closed after every line, so that nothing is lost when the app or the
 * power goes. */
static bool csv_write(App* app, const CsvRow* row) {
    char path[48];
    csv_path(&row->time, path, sizeof(path));
    furi_mutex_acquire(app->sd_mutex, FuriWaitForever);
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, path, FSAM_READ_WRITE, FSOM_OPEN_APPEND);
    if(ok) {
        uint64_t end = storage_file_size(file);
        const char* before = "";
        if(!end) {
            before = NETATMO_CSV_HEADER;
        } else {
            /* A line cut off by a power loss must not swallow this one. */
            char last = 0;
            ok = storage_file_seek(file, end - 1, true) &&
                 storage_file_read(file, &last, 1) == 1 && storage_file_seek(file, end, true);
            if(last != '\n') before = "\n";
        }
        size_t size = strlen(before);
        if(ok && size) ok = storage_file_write(file, before, size) == size;
        size = strlen(row->line);
        if(ok) ok = storage_file_write(file, row->line, size) == size;
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    furi_mutex_release(app->sd_mutex);
    if(!ok) FURI_LOG_W(TAG, "Cannot write %s", path);
    return ok;
}

/* Call with app->mutex held. */
static void csv_drop(App* app, uint8_t index) {
    free(app->csv_waiting[index].line);
    app->csv_waiting_count--;
    memmove(
        &app->csv_waiting[index],
        &app->csv_waiting[index + 1],
        (app->csv_waiting_count - index) * sizeof(CsvRow));
}

/* Saves the waiting readings in order.  This has its own thread because it can take
 * long: while the file is copied over USB, for example, opening it waits. */
static int32_t csv_thread_callback(void* context) {
    App* app = context;
    bool running;
    do {
        running = app->csv_running; /* once more after the end */
        for(;;) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            bool any = app->csv_waiting_count > 0;
            CsvRow row = app->csv_waiting[0]; /* csv_append() leaves the first one alone */
            furi_mutex_release(app->mutex);
            if(!any || !csv_write(app, &row)) break;

            furi_mutex_acquire(app->mutex, FuriWaitForever);
            csv_drop(app, 0);
            app->csv_rows++;
            furi_mutex_release(app->mutex);
            if(row.id == app->trend_id) app->trend_dirty = true;
        }
        if(running) furi_thread_flags_wait(1, FuriFlagWaitAny, CSV_RETRY_MS);
    } while(running);
    return 0;
}

static void csv_start(App* app) {
    app->csv_running = true;
    app->csv_thread = furi_thread_alloc_ex("NetatmoCsv", 2048, csv_thread_callback, app);
    furi_thread_start(app->csv_thread);
}

static void csv_wake(App* app) {
    furi_thread_flags_set(furi_thread_get_id(app->csv_thread), 1);
}

static void csv_stop(App* app) {
    app->csv_running = false;
    csv_wake(app);
    furi_thread_join(app->csv_thread);
    furi_thread_free(app->csv_thread);
    while(app->csv_waiting_count)
        csv_drop(app, 0);
}

/* Add a full or undocumented frame to today's CSV file. */
static void csv_append(App* app, const RxFrame* frame) {
    const NetatmoReading* reading = &frame->reading;
    if(!(reading->fields & NetatmoFieldBattery) && reading->kind != NetatmoKindOther) return;

    CsvRow row = {.id = reading->id, .tick = furi_get_tick()};
    furi_hal_rtc_get_datetime(&row.time);
    char time[32];
    snprintf(
        time,
        sizeof(time),
        "%04u-%02u-%02u %02u:%02u:%02u",
        (unsigned)row.time.year,
        (unsigned)row.time.month,
        (unsigned)row.time.day,
        (unsigned)row.time.hour,
        (unsigned)row.time.minute,
        (unsigned)row.time.second);

    uint16_t ppm = 0;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id == reading->id && (reading->fields & NetatmoFieldCo2)) {
            ppm = netatmo_co2_ppm(&app->co2_cal[i], reading->co2_raw);
        }
    }
    char line[256];
    if(!netatmo_csv_row(reading, time, ppm, frame->rssi, line, sizeof(line))) return;
    row.line = strdup(line);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    /* Full: give up the oldest, except the first one, which is being saved. */
    if(app->csv_waiting_count == CSV_WAITING_MAX) csv_drop(app, 1);
    app->csv_waiting[app->csv_waiting_count++] = row;
    furi_mutex_release(app->mutex);
    csv_wake(app);
}

/* A reading that looks like one of an outdoor module can come from an indoor one with
 * nearly empty batteries.  That one was seen as an indoor module before. */
static void correct_kind(const App* app, NetatmoReading* reading) {
    bool indoor = false;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const NetatmoReading* known = &app->sensors[i].data;
        if(known->id == reading->id && known->kind == NetatmoKindIndoor) indoor = true;
    }
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id == reading->id) indoor = true;
    }
    if(indoor) netatmo_as_indoor(reading);
}

static bool custom_event_callback(void* context, uint32_t event) {
    App* app = context;
    if(event != EVENT_FRAME) return false;

    RxFrame frame;
    while(furi_message_queue_get(app->rx_queue, &frame, 0) == FuriStatusOk) {
        correct_kind(app, &frame.reading);
        if(apply_frame(app, &frame)) {
            notification_message(app->notifications, &sequence_blink_green_100);
        }
        refresh_view(app->view_main); /* shows the mark at once */
        FURI_LOG_I(
            TAG,
            "%s id=%08lX sync=%04X rssi=%d restarts=%lu",
            netatmo_kind_name(frame.reading.kind),
            (unsigned long)frame.reading.id,
            frame.reading.sync,
            frame.rssi,
            (unsigned long)app->rx_restarts);
        char hex[NETATMO_FRAME_MAX * 2 + 1];
        for(uint8_t i = 0; i < frame.reading.raw_size; ++i) {
            snprintf(&hex[i * 2], 3, "%02X", frame.reading.raw[i]);
        }
        FURI_LOG_I(TAG, "raw %s", hex);
        if(frame.reading.fields & NetatmoFieldCo2) {
            calibrate_auto(app, frame.reading.id);
            co2_alarm(app, frame.reading.id);
        }
        csv_append(app, &frame);
    }
    return true;
}

/* --- Radio -------------------------------------------------------------- */

static uint8_t cc1101_read_status(uint8_t addr) {
    uint8_t tx[2] = {(uint8_t)(addr | 0xC0), 0};
    uint8_t rx[2] = {0};
    furi_hal_spi_acquire(&furi_hal_spi_bus_handle_subghz);
    furi_hal_spi_bus_trx(&furi_hal_spi_bus_handle_subghz, tx, rx, sizeof(tx), 1000);
    furi_hal_spi_release(&furi_hal_spi_bus_handle_subghz);
    return rx[1];
}

/* RXBYTES can be misread while the chip updates it (CC1101 errata), so read
 * it until two values agree. */
static uint8_t cc1101_rx_bytes(void) {
    uint8_t value = cc1101_read_status(CC1101_STATUS_RXBYTES);
    for(int i = 0; i < 4; ++i) {
        uint8_t again = cc1101_read_status(CC1101_STATUS_RXBYTES);
        if(again == value) break;
        value = again;
    }
    return value;
}

static void cc1101_read_rx_fifo(uint8_t* data, uint8_t size) {
    uint8_t tx[64] = {0};
    uint8_t rx[64] = {0};
    furi_check(size < sizeof(tx));
    tx[0] = 0xFF; // FIFO, read, burst
    furi_hal_spi_acquire(&furi_hal_spi_bus_handle_subghz);
    furi_hal_spi_bus_trx(&furi_hal_spi_bus_handle_subghz, tx, rx, (size_t)size + 1, 1000);
    furi_hal_spi_release(&furi_hal_spi_bus_handle_subghz);
    memcpy(data, &rx[1], size);
}

/* SFRX is only allowed in IDLE or RXFIFO_OVERFLOW; flushing while receiving
 * leaves the CC1101 deaf. */
static void radio_restart_rx(App* app) {
    furi_hal_subghz_idle();
    furi_hal_subghz_flush_rx();
    netatmo_stream_restart(&app->stream);
    furi_hal_subghz_rx();
}

static uint32_t region_frequency(const App* app) {
    return app->region_us ? FREQUENCY_US : FREQUENCY_EU;
}

static void radio_configure(App* app, uint8_t rate) {
    uint8_t preset[sizeof(netatmo_radio_preset)];
    memcpy(preset, netatmo_radio_preset, sizeof(preset));
    preset[PRESET_MDMCFG4_VALUE] = bit_rates[rate].mdmcfg4;
    preset[PRESET_MDMCFG3_VALUE] = bit_rates[rate].mdmcfg3;

    /* Resets the chip first, so any previous state (even sleep) is fine. */
    furi_hal_subghz_load_custom_preset(preset);
    uint32_t frequency = region_frequency(app) + bit_rates[rate].offset;
    furi_hal_subghz_set_frequency_and_path(frequency);
    FURI_LOG_I(TAG, "tuned to %lu Hz, %sbit/s", (unsigned long)frequency, bit_rates[rate].name);
    app->rate = rate;
    radio_restart_rx(app);
}

/* Runs in the receiver thread, which must never wait for the GUI: the FIFO
 * overflows after about 5 ms. */
static void on_frame(const NetatmoReading* reading, void* context) {
    App* app = context;
    app->got_frame = true;
    if(reading->fields & NetatmoFieldBattery) {
        app->got_full_frame = true;
    }

    RxFrame frame = {.reading = *reading, .rssi = -200};
    /* The burst may just have ended, so use the strongest recent sample. */
    for(int i = 0; i < RSSI_HISTORY; ++i) {
        if(app->rssi_history[i] > frame.rssi) frame.rssi = app->rssi_history[i];
    }

    if(furi_message_queue_put(app->rx_queue, &frame, 0) != FuriStatusOk) return;
    /* One pending event drains the whole queue. */
    if(furi_message_queue_get_count(app->rx_queue) == 1) {
        view_dispatcher_send_custom_event(app->dispatcher, EVENT_FRAME);
    }
}

static int32_t rx_thread_callback(void* context) {
    App* app = context;
    uint32_t last_data = furi_get_tick();
    uint32_t rate_timer = last_data;
    uint32_t dwell = RATE_DWELL_MS;

    while(app->rx_running) {
        uint32_t now = furi_get_tick();
        uint8_t status = cc1101_rx_bytes();
        uint8_t available = status & 0x7f;

        if((status & 0x80) || (now - last_data) > STREAM_STALL_MS) {
            app->rx_restarts++;
            radio_restart_rx(app);
            last_data = now;
        } else if(available > 1) {
            /* Leave one byte: emptying the FIFO while a byte is being written
             * can duplicate it (CC1101 errata). */
            uint8_t data[63];
            uint8_t size = available - 1;
            if(size > sizeof(data)) size = sizeof(data);
            cc1101_read_rx_fifo(data, size);
            last_data = now;

            app->rssi_history[app->rssi_pos] =
                (int16_t)((int8_t)cc1101_read_status(CC1101_STATUS_RSSI) / 2 - 74);
            app->rssi_pos = (app->rssi_pos + 1) % RSSI_HISTORY;

            netatmo_stream_feed(&app->stream, data, size, on_frame, app);
        }

        if(app->got_full_frame) {
            dwell = RATE_HOLD_MS;
            rate_timer = now;
        } else if(app->got_frame && dwell == RATE_DWELL_MS) {
            /* Short frames survive a slightly wrong bit rate, long ones do
             * not, so do not settle yet. */
            dwell = RATE_CONFIRM_MS;
            rate_timer = now;
        }
        app->got_frame = false;
        app->got_full_frame = false;

        bool retune = app->retune;
        if(retune || now - rate_timer > dwell) {
            app->retune = false;
            radio_configure(app, retune ? 0 : (app->rate + 1) % BIT_RATE_COUNT);
            dwell = RATE_DWELL_MS;
            rate_timer = now;
            last_data = now;
        }
        furi_delay_ms(1);
    }
    return 0;
}

static void refresh_timer_callback(void* context) {
    App* app = context;
    int32_t rssi = (int32_t)furi_hal_subghz_get_rssi();
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->last_rssi_dbm = rssi;
    app->blink_on = !app->blink_on;
    furi_mutex_release(app->mutex);
    refresh_view(app->view_main);
    refresh_view(app->view_detail);
    refresh_view(app->view_report);
    refresh_view(app->view_trend);
}

static void radio_start(App* app) {
    if(!furi_hal_subghz_is_frequency_valid(FREQUENCY_EU) ||
       !furi_hal_subghz_is_frequency_valid(FREQUENCY_US)) {
        FURI_LOG_E(TAG, "Frequency not supported by this firmware");
        app->radio_ok = false;
        return;
    }

    for(int i = 0; i < RSSI_HISTORY; ++i)
        app->rssi_history[i] = -200;
    radio_configure(app, 0);
    app->radio_ok = true;

    app->rx_running = true;
    app->rx_thread = furi_thread_alloc_ex("NetatmoRx", 4096, rx_thread_callback, app);
    furi_thread_set_priority(app->rx_thread, FuriThreadPriorityHigh);
    furi_thread_start(app->rx_thread);
}

static void radio_stop(App* app) {
    if(app->rx_thread) {
        app->rx_running = false;
        furi_thread_join(app->rx_thread);
        furi_thread_free(app->rx_thread);
        app->rx_thread = NULL;
    }
    if(app->radio_ok) {
        furi_hal_subghz_idle();
        furi_hal_subghz_sleep();
    }
}

static void clear_sensors(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    memset(app->sensors, 0, sizeof(app->sensors));
    app->sensor_count = 0;
    app->selected = 0;
    app->frames_total = 0;
    memset(app->unconfirmed, 0, sizeof(app->unconfirmed));
    furi_mutex_release(app->mutex);
}

static void remove_selected_sensor(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0 && app->selected < app->sensor_count) {
        remove_sensor_at(app, app->selected);
    }
    furi_mutex_release(app->mutex);
}

static void select_previous(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0) {
        app->selected = (app->selected + app->sensor_count - 1) % app->sensor_count;
    }
    furi_mutex_release(app->mutex);
}

static void select_next(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0) {
        app->selected = (app->selected + 1) % app->sensor_count;
    }
    furi_mutex_release(app->mutex);
}

static void cycle_list_reading(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->list_reading = (app->list_reading + 1) % ListReadingCount;
    furi_mutex_release(app->mutex);
}

/* One step back towards the first reading.  False if the list already shows it, or
 * if it is empty and looks the same for all of them. */
static bool previous_list_reading(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    bool moved = app->list_reading > 0 && app->sensor_count > 0;
    if(moved) app->list_reading--;
    furi_mutex_release(app->mutex);
    return moved;
}

static bool main_input_callback(InputEvent* event, void* context) {
    App* app = context;

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeShort || event->type == InputTypeLong) {
            view_dispatcher_stop(app->dispatcher);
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
                config_open(app);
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
        clear_sensors(app);
        refresh_view(app->view_main);
        return true;
    }

    return false;
}

static bool detail_input_callback(InputEvent* event, void* context) {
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
        default:
            break;
        }
    } else if(event->type == InputTypeLong && event->key == InputKeyOk) {
        remove_selected_sensor(app);
        refresh_view(app->view_main);
        view_dispatcher_switch_to_view(app->dispatcher, ViewIdMain);
        return true;
    }

    return false;
}

static bool trend_input_callback(InputEvent* event, void* context) {
    App* app = context;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;
    switch(event->key) {
    case InputKeyLeft:
    case InputKeyBack:
        /* Only a new press: a held key would go on in the next screen. */
        if(event->type == InputTypeShort) {
            refresh_view(app->view_detail);
            view_dispatcher_switch_to_view(app->dispatcher, ViewIdDetail);
            trend_close(app);
        }
        return true;
    case InputKeyUp:
        select_previous(app);
        break;
    case InputKeyDown:
        select_next(app);
        break;
    case InputKeyOk:
        if(event->type != InputTypeShort) return true;
        app->trend_hours_index = (app->trend_hours_index + 1) % sizeof(trend_hours);
        break;
    default:
        return true;
    }
    trend_update(app);
    refresh_view(app->view_trend);
    return true;
}

static View* create_view(App* app, ViewDrawCallback draw, ViewInputCallback input) {
    View* view = view_alloc();
    view_set_context(view, app); /* input callbacks receive this */
    view_allocate_model(view, ViewModelTypeLockFree, sizeof(App*));
    with_view_model(view, App * *model, { *model = app; }, false);
    view_set_draw_callback(view, draw);
    view_set_input_callback(view, input);
    return view;
}

static App* app_alloc(void) {
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));

    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->sd_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->rx_queue = furi_message_queue_alloc(8, sizeof(RxFrame));

    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->gui = furi_record_open(RECORD_GUI);

    app->view_main = create_view(app, draw_main, main_input_callback);
    app->view_detail = create_view(app, draw_detail, detail_input_callback);
    app->view_report = create_view(app, draw_report, report_input_callback);
    app->view_trend = create_view(app, draw_trend, trend_input_callback);

    config_load(app);
    app->config_list = config_list_alloc(app);
    app->calibrate_dialog = dialog_alloc(app, calibrate_result);
    app->prune_dialog = dialog_alloc(app, prune_result);

    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->dispatcher, custom_event_callback);
    view_dispatcher_add_view(app->dispatcher, ViewIdMain, app->view_main);
    view_dispatcher_set_tick_event_callback(
        app->dispatcher, tick_event_callback, furi_ms_to_ticks(250));
    view_dispatcher_add_view(app->dispatcher, ViewIdDetail, app->view_detail);
    view_dispatcher_add_view(app->dispatcher, ViewIdReport, app->view_report);
    view_dispatcher_add_view(app->dispatcher, ViewIdTrend, app->view_trend);
    view_dispatcher_add_view(
        app->dispatcher, ViewIdConfig, variable_item_list_get_view(app->config_list));
    view_dispatcher_add_view(
        app->dispatcher, ViewIdCalibrate, dialog_ex_get_view(app->calibrate_dialog));
    view_dispatcher_add_view(app->dispatcher, ViewIdPrune, dialog_ex_get_view(app->prune_dialog));
    view_dispatcher_attach_to_gui(app->dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Bring the radio up *before* the main view is shown: radio_start() takes
     * tens of milliseconds and nothing repaints until the 500 ms timer tick,
     * so switching first paints "radio error" for about half a second. */
    co2_cal_load(app);
    app->prune_pending = true;
    csv_start(app);
    radio_start(app);

    view_dispatcher_switch_to_view(app->dispatcher, ViewIdMain);

    app->timer = furi_timer_alloc(refresh_timer_callback, FuriTimerTypePeriodic, app);
    furi_timer_start(app->timer, furi_ms_to_ticks(REFRESH_MS));

    return app;
}

static void app_free(App* app) {
    furi_timer_stop(app->timer);
    furi_timer_free(app->timer);

    radio_stop(app);
    scan_stop(app);
    csv_stop(app);
    if(app->report) report_close(app);
    if(app->trend) trend_close(app);

    view_dispatcher_remove_view(app->dispatcher, ViewIdMain);
    view_dispatcher_remove_view(app->dispatcher, ViewIdDetail);
    view_dispatcher_remove_view(app->dispatcher, ViewIdConfig);
    view_dispatcher_remove_view(app->dispatcher, ViewIdCalibrate);
    view_dispatcher_remove_view(app->dispatcher, ViewIdPrune);
    view_dispatcher_remove_view(app->dispatcher, ViewIdReport);
    view_dispatcher_remove_view(app->dispatcher, ViewIdTrend);
    view_free(app->view_main);
    view_free(app->view_detail);
    view_free(app->view_report);
    view_free(app->view_trend);
    variable_item_list_free(app->config_list);
    dialog_ex_free(app->calibrate_dialog);
    dialog_ex_free(app->prune_dialog);
    view_dispatcher_free(app->dispatcher);

    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_message_queue_free(app->rx_queue);
    furi_mutex_free(app->mutex);
    furi_mutex_free(app->sd_mutex);
    free(app);
}

int32_t netatmo_weather_app(void* p) {
    UNUSED(p);
    App* app = app_alloc();
    view_dispatcher_run(app->dispatcher);
    app_free(app);
    return 0;
}
