/*
 * Shared by the parts of the app: its state, and the functions that other files use.
 */
#pragma once

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/dialog_ex.h>
#include <gui/modules/number_input.h>
#include <gui/modules/variable_item_list.h>
#include <gui/modules/widget.h>
#include <notification/notification.h>
#include <storage/storage.h>
#include <datetime/datetime.h>

#include "netatmo_protocol.h"
#include "netatmo_history.h"

#define TAG "NetatmoWeather"

#define CO2_CAL_MAX     8
#define CO2_SAMPLES     6 /* one comes every 5 minutes or so */
#define CO2_CAL_DAYS    7 /* CSV files to search for the lowest level */
/* A lowest level above this is no fresh air.  A room that was only partly aired
 * reached 570 ppm: taking that for 420 would make all values 200 ppm too low. */
#define CO2_CAL_MAX_PPM 500
#define CO2_ENTER_MIN   300 /* ppm value from the Netatmo app */
#define CO2_ENTER_MAX   5000
#define CO2_STEADY_PPM  100 /* more change within 10 minutes makes a match doubtful */
#define SECONDS_PER_DAY (24 * 60 * 60)
#define CO2_CAL_PATH    APP_DATA_PATH("co2.txt")
#define BLOCK_MAX       32
#define BLOCK_PATH      APP_DATA_PATH("blocked.txt")

/* Readings that could not be saved yet, e.g. while the file is copied over USB */
#define CSV_WAITING_MAX 32
#define CSV_RETRY_MS    3000
#define CSV_LATE_MS     2000 /* tell the user from then on */

/* CO2 alert levels offered in Config, in ppm */
#define CO2_ALERT_MIN     800
#define CO2_ALERT_MAX     3000
#define CO2_ALERT_STEP    200
#define CO2_ALERT_DEFAULT 1600

#define SENSOR_MAX    24 /* a few stations with their modules */
#define STALE_MS      (10 * 60 * 1000)
#define SILENT_MS     (5 * 60 * 1000) /* below the active devices from then on */
#define REFRESH_MS    500
#define BASE_ROW_MS   (10 * 60 * 1000) /* a base station sends every 6 s */
#define BASE_LOST_MS  60000
/* Mark next to the ID after a frame.  It goes at the first refresh after this
 * time, so it shows for 1.5 s (long frames: 2 s) on average. */
#define HEARD_MS      (1500 - REFRESH_MS / 2)
#define HEARD_LONG_MS (2000 - REFRESH_MS / 2)
#define EVENT_FRAME   1
#define EVENT_WAKE    2 /* a key ends the screensaver */
#define RSSI_HISTORY  6
#define RSSI_FRAMES   4 /* about 25 s, a device sends every 6 s */

typedef enum {
    ViewIdMain,
    ViewIdDetail,
    ViewIdConfig,
    ViewIdCalibrate,
    ViewIdCalibrateMenu,
    ViewIdCalibrateNumber,
    ViewIdPrune,
    ViewIdReport,
    ViewIdTrend,
    ViewIdQuit,
    ViewIdClear,
    ViewIdDevice,
    ViewIdAbout,
} ViewId;

/* The questions of ask_open() */
typedef enum {
    AskClearList,
    AskBlock,
    AskUnblock,
} Ask;

typedef enum {
    ConfigItemTemp,
    ConfigItemRegion,
    ConfigItemCalibrate,
    ConfigItemAlert,
    ConfigItemBeep,
    ConfigItemSaver,
    ConfigItemBlocked,
    ConfigItemPrune,
    ConfigItemHistory,
    ConfigItemDelete,
    ConfigItemAbout,
} ConfigItem;

typedef enum {
    ListReadingValue = 0,
    ListReadingCo2,
    ListReadingModule, /* what the module reports about itself: battery and link */
    ListReadingSignal, /* how well the Flipper receives it, to locate a module */
    ListReadingCount,
} ListReading;

typedef struct {
    bool used;
    bool silent; /* in the lower part of the list, see arrange_sensors() */
    NetatmoReading data; /* merged from all frame types of this sensor */
    uint16_t co2_ppm; /* 0 = module not calibrated */
    float wind_max_kmh; /* highest value received since the app started */
    int16_t rssi; /* dBm, best of the last RSSI_FRAMES frames */
    int16_t rssi_frames[RSSI_FRAMES];
    uint32_t last_seen; /* any frame */
    uint32_t last_long; /* frame long enough for a full reading */
    uint32_t last_reading; /* full reading; short status frames do not count */
    uint32_t last_co2;
    NetatmoCo2Sample co2_samples[CO2_SAMPLES];
    uint8_t co2_next; /* oldest sample */
    uint32_t last_row; /* base station: last CSV row, 0 = none */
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
    View* view_calibrate; /* options for one module */
    NumberInput* calibrate_number;
    DialogEx* calibrate_dialog;
    DialogEx* prune_dialog;
    DialogEx* quit_dialog;
    DialogEx* ask_dialog;
    Ask ask;
    char ask_header[24];
    View* view_device; /* remove or block one device */
    uint32_t device_id; /* which one; also for unblocking */
    uint8_t device_option;
    VariableItem* config_blocked;
    Widget* about;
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
    bool picked; /* by the user, below the top of the list */
    bool list_shown;
    uint8_t list_reading;
    uint32_t frames_total;
    uint32_t unconfirmed[SENSOR_MAX]; /* IDs received once, not listed yet */
    uint8_t unconfirmed_next; /* entry to overwrite next */

    /* Changed by the GUI thread only, one entry at a time, and read by all others
     * without a lock; 0 = unused. */
    volatile uint32_t blocked[BLOCK_MAX];

    NetatmoCo2Cal co2_cal[CO2_CAL_MAX];
    uint8_t co2_cal_count;
    uint32_t indoor_ids[SENSOR_MAX + CO2_CAL_MAX]; /* offered for calibration in Config */
    uint8_t indoor_count;
    NetatmoCo2Cal co2_new; /* waits for confirmation; raw 0 = nothing to set */
    bool co2_delete; /* the question is about deleting co2_new.id instead */
    NetatmoCo2Match co2_match; /* for the ppm value being entered */
    uint8_t calibrate_option;
    bool calibrate_from_detail; /* Back goes there, otherwise to Config */
    char calibrate_header[16];
    char calibrate_text[96];
    uint8_t prune; /* index in prune_days[] */
    bool prune_pending; /* at the start, see prune_at_start() */
    bool prune_all; /* the question is about the whole history */
    char prune_header[24];
    char prune_text[96];

    volatile bool region_us;
    volatile bool retune; /* tells the receiver thread that the region changed */
    volatile uint16_t co2_alert; /* ppm, highlighted from this level on */
    bool co2_beep;
    volatile bool fahrenheit; /* on the screen only, the CSV keeps Celsius */

    ViewPort* saver; /* the screensaver */
    uint8_t saver_index; /* in saver_seconds[] */
    bool saver_shown;
    uint32_t saver_id; /* module shown last */
    uint32_t saver_usual_id; /* the same, unless that one stands in for this one */
    FuriPubSub* input_events;
    FuriPubSubSubscription* input_subscription;
    volatile uint32_t last_input; /* any key */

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
    uint8_t report_module; /* 0 = overview, then the modules */
    uint8_t report_page; /* see ReportPage */
    NetatmoOverview report_overview;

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

/* The screensaver starts after this time without a key; 0 = never. */
static const uint8_t saver_seconds[] = {0, 30, 120};
#define SAVER_COUNT   (sizeof(saver_seconds) / sizeof(saver_seconds[0]))
#define SAVER_DEFAULT 2

/* --- app_storage.c --- */

void config_load(App* app);
bool config_save(const App* app);
uint32_t date_today(void);
void format_date(uint32_t date, char* out, size_t size);
int32_t date_to_days(uint32_t date);
bool is_older(uint32_t date, uint8_t days);
bool co2_cal_save(App* app);
void co2_cal_load(App* app);
bool blocklist_save(const App* app);
void blocklist_load(App* app);
void csv_path(const DateTime* day, char* out, size_t size);
void csv_feed(
    App* app,
    const char* path,
    uint32_t start_time,
    const volatile bool* cancel,
    NetatmoLineCallback callback,
    void* context);
#define PRUNE_ALL 255 /* instead of a number of days; never a setting */
uint32_t prune_csv(uint8_t days, bool delete);
void csv_start(App* app);
void csv_stop(App* app);
void csv_append(App* app, const RxFrame* frame);

/* --- app_radio.c --- */

void radio_start(App* app);
void radio_stop(App* app);
const char* radio_rate_name(const App* app); /* e.g. "100.8k" */

/* --- app_sensors.c --- */

uint32_t sensor_age(const Sensor* sensor);
bool co2_is_high(const App* app, const Sensor* sensor);
void update_co2(App* app, Sensor* sensor);
bool apply_frame(App* app, const RxFrame* frame);
void co2_alarm(App* app, uint32_t id);
void correct_kind(const App* app, NetatmoReading* reading);
void clear_sensors(App* app);
void remove_device(App* app, uint32_t id);
void arrange_sensors(App* app);
bool base_row_due(App* app, uint32_t id);
void select_previous(App* app);
void select_next(App* app);
void cycle_list_reading(App* app);
bool previous_list_reading(App* app);

/* --- app_calibration.c --- */

void scan_stop(App* app);
void calibrate_open(App* app, uint32_t id, bool from_detail);
void draw_calibrate(Canvas* canvas, void* context);
bool calibrate_input_callback(InputEvent* event, void* context);
void calibrate_low(App* app, uint32_t id, uint32_t raw);
void calibrate_auto(App* app, uint32_t id);
const NetatmoCo2Cal* calibration_find(const App* app, uint32_t id);
void scan_finish(App* app);
void calibrate_result(DialogExResult result, void* context);

/* --- app_block.c --- */

bool is_blocked(const App* app, uint32_t id);
void ask_open(App* app, Ask ask);
void ask_result(DialogExResult result, void* context);
void device_open(App* app);
void draw_device(Canvas* canvas, void* context);
bool device_input_callback(InputEvent* event, void* context);
void config_blocked_changed(VariableItem* item);
void config_show_blocked(App* app, bool reset);
void config_ask_unblock(App* app);

/* --- app_config.c --- */

void prune_at_start(App* app);
void prune_result(DialogExResult result, void* context);
void config_open(App* app, uint32_t id);
VariableItemList* config_list_alloc(App* app);

/* --- app_screens.c --- */

App* app_from_model(void* context);
void draw_options(Canvas* canvas, const char* const* options, uint8_t count, uint8_t selected);
void refresh_view(View* view);
void draw_main(Canvas* canvas, void* context);
/* Tom Thumb 4x6 for compact labels */
extern const uint8_t u8g2_font_tom_thumb_4x6_tr[];
void draw_detail(Canvas* canvas, void* context);
bool main_input_callback(InputEvent* event, void* context);
bool detail_input_callback(InputEvent* event, void* context);

/* --- app_history.c --- */

void report_open(App* app);
void report_close(App* app);
void draw_report(Canvas* canvas, void* context);
bool report_input_callback(InputEvent* event, void* context);
void trend_update(App* app);
void trend_open(App* app);
void trend_close(App* app);
void draw_trend(Canvas* canvas, void* context);
bool trend_input_callback(InputEvent* event, void* context);

/* --- app_saver.c --- */

void saver_start(App* app);
void saver_stop(App* app);
void saver_update(App* app);

/* --- netatmo_weather.c --- */
