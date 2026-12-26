/* Files on the SD card: settings, CO2 calibrations and the CSV files. */
#include "app.h"

#include <flipper_format/flipper_format.h>
#include <stdlib.h>

/* Pieces in which the CSV files are read for the history */
#define HISTORY_PIECE 4096
#define HISTORY_PROBE 400 /* holds one complete line */

#define CONFIG_PATH    APP_DATA_PATH("config.txt")
#define CONFIG_TYPE    "Netatmo Weather config"
#define CONFIG_VERSION 1
#define CONFIG_TEMP    "Temperature"
#define CONFIG_REGION  "Region"
#define CONFIG_PRUNE   "Prune days"
#define CONFIG_ALERT   "CO2 alert ppm"
#define CONFIG_BEEP    "CO2 beep"
#define CONFIG_SAVER   "Screensaver seconds"

/* Settings and calibrations: a power loss while saving must not destroy them.  The
 * text is first written to a second file with an end mark, then to the real one, and
 * the second file is removed.  (Renaming is no help: some firmwares copy.) */
#define SMALL_FILE_MAX 512 /* 8 calibrations need 400, 32 blocked devices 288 */
#define SMALL_FILE_END "#end\n"

static bool small_file_write(Storage* storage, const char* path, const char* text, size_t size) {
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS) &&
              storage_file_write(file, text, size) == size;
    if(!storage_file_close(file)) ok = false;
    storage_file_free(file);
    return ok;
}

static void small_file_second_path(const char* path, char* out, size_t size) {
    snprintf(out, size, "%s.new", path);
}

static bool small_file_save(const char* path, const char* text, size_t size) {
    const size_t end = strlen(SMALL_FILE_END);
    char second[48];
    small_file_second_path(path, second, sizeof(second));
    char* marked = malloc(size + end);
    memcpy(marked, text, size);
    memcpy(marked + size, SMALL_FILE_END, end);
    Storage* storage = furi_record_open(RECORD_STORAGE);
    bool ok = small_file_write(storage, second, marked, size + end) &&
              small_file_write(storage, path, text, size);
    if(ok) storage_simply_remove(storage, second);
    furi_record_close(RECORD_STORAGE);
    free(marked);
    return ok;
}

/* Before loading: a complete second file means that the real one may be damaged.  If
 * it is not complete, the real one was not touched yet. */
static void small_file_recover(const char* path) {
    const size_t end = strlen(SMALL_FILE_END);
    char second[48];
    small_file_second_path(path, second, sizeof(second));
    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(storage_file_exists(storage, second)) {
        char* text = malloc(SMALL_FILE_MAX + end);
        File* file = storage_file_alloc(storage);
        size_t size = 0;
        if(storage_file_open(file, second, FSAM_READ, FSOM_OPEN_EXISTING)) {
            size = storage_file_read(file, text, SMALL_FILE_MAX + end);
        }
        storage_file_close(file);
        storage_file_free(file);
        bool complete = size >= end && !memcmp(text + size - end, SMALL_FILE_END, end);
        bool ok = !complete || small_file_write(storage, path, text, size - end);
        if(ok) storage_simply_remove(storage, second);
        FURI_LOG_I(TAG, "%s: %s", second, !complete ? "ignored" : ok ? "restored" : "error");
        free(text);
    }
    furi_record_close(RECORD_STORAGE);
}

/* A missing or damaged file leaves the defaults. */
void config_load(App* app) {
    app->co2_alert = CO2_ALERT_DEFAULT;
    app->co2_beep = true;
    app->saver_index = SAVER_DEFAULT;
    small_file_recover(CONFIG_PATH);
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
        flipper_format_rewind(file);
        uint32_t seconds = 0;
        if(flipper_format_read_uint32(file, CONFIG_SAVER, &seconds, 1)) {
            for(uint8_t i = 0; i < SAVER_COUNT; ++i) {
                if(saver_seconds[i] == seconds) app->saver_index = i;
            }
        }
    }
    furi_string_free(text);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
}

bool config_save(const App* app) {
    char text[SMALL_FILE_MAX];
    int size = snprintf(
        text,
        sizeof(text),
        "Filetype: " CONFIG_TYPE "\nVersion: %u\n" CONFIG_TEMP ": %s\n" CONFIG_REGION
        ": %s\n" CONFIG_PRUNE ": %u\n" CONFIG_ALERT ": %u\n" CONFIG_BEEP ": %s\n" CONFIG_SAVER
        ": %u\n",
        CONFIG_VERSION,
        app->fahrenheit ? "F" : "C",
        app->region_us ? "US" : "EU",
        prune_days[app->prune],
        app->co2_alert,
        app->co2_beep ? "true" : "false",
        saver_seconds[app->saver_index]);
    return small_file_save(CONFIG_PATH, text, size);
}

uint32_t date_today(void) {
    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    return now.year * 10000 + now.month * 100 + now.day;
}

void format_date(uint32_t date, char* out, size_t size) {
    snprintf(
        out,
        size,
        "%04u-%02u-%02u",
        (unsigned)(date / 10000),
        (unsigned)(date / 100 % 100),
        (unsigned)(date % 100));
}

int32_t date_to_days(uint32_t date) {
    DateTime day = {
        .year = date / 10000,
        .month = date / 100 % 100,
        .day = date % 100,
    };
    return (int32_t)(datetime_datetime_to_timestamp(&day) / SECONDS_PER_DAY);
}

/* False without a date (other files), or if it is in the future: that is kept. */
bool is_older(uint32_t date, uint8_t days) {
    return date && date_to_days(date_today()) - date_to_days(date) > days;
}

bool co2_cal_save(App* app) {
    char* text = malloc(SMALL_FILE_MAX);
    size_t size = 0;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        const NetatmoCo2Cal* cal = &app->co2_cal[i];
        char date[16];
        char checked[16] = "";
        format_date(cal->date, date, sizeof(date));
        if(cal->checked) format_date(cal->checked, checked, sizeof(checked));
        size += snprintf(
            text + size,
            SMALL_FILE_MAX - size,
            "%08lX %lu %u %s%s%s\n",
            (unsigned long)cal->id,
            (unsigned long)cal->raw,
            cal->ppm,
            date,
            *checked ? " " : "",
            checked);
    }
    bool ok = small_file_save(CO2_CAL_PATH, text, size);
    free(text);
    return ok;
}

/* Empty if there is none.  Free it after use. */
static char* small_file_load(const char* path) {
    small_file_recover(path);
    char* text = malloc(SMALL_FILE_MAX);
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    size_t size = 0;
    if(storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        size = storage_file_read(file, text, SMALL_FILE_MAX - 1);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    text[size] = '\0';
    return text;
}

bool blocklist_save(const App* app) {
    char text[BLOCK_MAX * 9 + 1];
    size_t size = 0;
    for(uint8_t i = 0; i < BLOCK_MAX; ++i) {
        if(!app->blocked[i]) continue;
        size +=
            snprintf(text + size, sizeof(text) - size, "%08lX\n", (unsigned long)app->blocked[i]);
    }
    return small_file_save(BLOCK_PATH, text, size);
}

void blocklist_load(App* app) {
    char* text = small_file_load(BLOCK_PATH);
    netatmo_blocklist_parse(text, app->blocked, BLOCK_MAX);
    free(text);
}

void co2_cal_load(App* app) {
    char* text = small_file_load(CO2_CAL_PATH);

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

void csv_path(const DateTime* day, char* out, size_t size) {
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

void csv_feed(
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

/* CSV files older than this many days: count them, or delete them and return
 * how many could not be deleted.  Other files are never touched. */
uint32_t prune_csv(uint8_t days, bool delete) {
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
                if(file_info_is_dir(&info) || !date) continue;
                if(days != PRUNE_ALL && !is_older(date, days)) continue;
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

void csv_start(App* app) {
    app->csv_running = true;
    app->csv_thread = furi_thread_alloc_ex("NetatmoCsv", 2048, csv_thread_callback, app);
    furi_thread_start(app->csv_thread);
}

static void csv_wake(App* app) {
    furi_thread_flags_set(furi_thread_get_id(app->csv_thread), 1);
}

void csv_stop(App* app) {
    app->csv_running = false;
    csv_wake(app);
    furi_thread_join(app->csv_thread);
    furi_thread_free(app->csv_thread);
    while(app->csv_waiting_count)
        csv_drop(app, 0);
}

/* Add a full or undocumented frame, or now and then a base station, to today's CSV
 * file. */
void csv_append(App* app, const RxFrame* frame) {
    const NetatmoReading* reading = &frame->reading;
    if(reading->kind == NetatmoKindBase) {
        if(!base_row_due(app, reading->id)) return;
    } else if(!(reading->fields & NetatmoFieldBattery) && reading->kind != NetatmoKindOther) {
        return;
    }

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
