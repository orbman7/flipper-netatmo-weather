/* History report and trend screens, with the thread that reads the CSV files. */
#include "app.h"

#define HISTORY_FILES_MAX 1500

static void report_line(const char* line, void* context) {
    App* app = context;
    NetatmoRecord record;
    if(!netatmo_record_parse(line, &record) || is_blocked(app, record.id)) return;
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
    netatmo_report_overview(app->report, &app->report_overview);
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

void report_open(App* app) {
    history_stop(app);
    NetatmoReport* report = malloc(sizeof(NetatmoReport));
    memset(report, 0, sizeof(NetatmoReport));
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->report = report;
    app->report_ready = false;
    app->report_files = 0;
    app->report_files_done = 0;
    app->report_module = 0;
    app->report_page = 0;
    furi_mutex_release(app->mutex);
    history_start(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdReport);
}

void report_close(App* app) {
    history_stop(app);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    NetatmoReport* report = app->report;
    app->report = NULL;
    furi_mutex_release(app->mutex);
    free(report);
}

/* The pages of a module: a summary, one for each kind of value it has, and the
 * calibration of a CO2 module. */
typedef enum {
    ReportPageSummary,
    ReportPageMetric, /* + NetatmoMetric */
    ReportPageCalibration = ReportPageMetric + NetatmoMetricCount,
    ReportPageCount,
} ReportPage;

static bool report_has_page(const NetatmoReportModule* module, uint8_t page) {
    if(page == ReportPageSummary) return true;
    if(page == ReportPageCalibration) return module->kind == NetatmoKindIndoor;
    return module->stats[page - ReportPageMetric].count > 0;
}

static void draw_report_overview(Canvas* canvas, const App* app) {
    const NetatmoOverview* all = &app->report_overview;
    char line[40];
    char time[24];
    canvas_draw_str(canvas, 2, 10, "History");
    canvas_set_font(canvas, FontSecondary);
    uint16_t days = app->report_files;
    snprintf(line, sizeof(line), "%u day%s", days, days == 1 ? "" : "s");
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 0, 13, 127, 13);

    canvas_draw_str(canvas, 2, 22, "From");
    netatmo_time_pretty(all->first, true, time, sizeof(time));
    canvas_draw_str(canvas, 30, 22, time);
    canvas_draw_str(canvas, 2, 31, "To");
    netatmo_time_pretty(all->last, true, time, sizeof(time));
    canvas_draw_str(canvas, 30, 31, time);
    int length =
        snprintf(line, sizeof(line), "%u module%s", all->modules, all->modules == 1 ? "" : "s");
    if(all->bases) {
        length += snprintf(
            line + length,
            sizeof(line) - length,
            ", %u base%s",
            all->bases,
            all->bases == 1 ? "" : "s");
    }
    if(all->unknown) {
        snprintf(line + length, sizeof(line) - length, ", %u other", all->unknown);
    }
    canvas_draw_str(canvas, 2, 42, line);
    uint8_t blocked = 0;
    for(uint8_t i = 0; i < BLOCK_MAX; ++i) {
        if(app->blocked[i]) blocked++;
    }
    snprintf(line, sizeof(line), "Blocked devices: %u", blocked);
    canvas_draw_str(canvas, 2, 51, line);
    snprintf(line, sizeof(line), "%lu records", (unsigned long)all->records);
    canvas_draw_str(canvas, 2, 60, line);
    /* More below */
    for(uint8_t i = 0; i < 4; ++i)
        canvas_draw_line(canvas, 120 - i, 60 - i, 120 + i, 60 - i);
}

static void draw_report_summary(Canvas* canvas, const NetatmoReportModule* module) {
    char line[40];
    char time[24];
    canvas_draw_str(canvas, 2, 24, "First");
    netatmo_time_pretty(module->first, true, time, sizeof(time));
    canvas_draw_str(canvas, 30, 24, time);
    canvas_draw_str(canvas, 2, 34, "Last");
    netatmo_time_pretty(module->last, true, time, sizeof(time));
    canvas_draw_str(canvas, 30, 34, time);
    snprintf(line, sizeof(line), "%lu records", (unsigned long)module->records);
    canvas_draw_str(canvas, 2, 44, line);
    for(uint8_t i = 0; i < NetatmoMetricCount; ++i) {
        if(!module->stats[i].count) continue;
        canvas_draw_str_aligned(canvas, 126, 44, AlignRight, AlignBottom, "Values >");
        break;
    }
    if(!module->strongest) return;
    canvas_draw_str(canvas, 2, 54, "Strongest signal (closest):");
    netatmo_time_pretty(module->strongest_time, false, time, sizeof(time));
    snprintf(line, sizeof(line), "%d dBm,  %s", module->strongest, time);
    canvas_draw_str(canvas, 2, 63, line);
}

/* CO2 calibration of a module */
static void
    draw_report_calibration(Canvas* canvas, const App* app, const NetatmoReportModule* module) {
    char line[40];
    const NetatmoCo2Cal* cal = NULL;
    for(uint8_t i = 0; i < app->history_cal_count; ++i) {
        if(app->history_cal[i].id == module->id) cal = &app->history_cal[i];
    }
    if(!cal) {
        canvas_draw_str(canvas, 2, 26, "CO2 is not calibrated.");
        canvas_draw_str(canvas, 2, 38, "There are no ppm values yet.");
        canvas_draw_str(canvas, 2, 50, "See CO2 calib. in Config.");
        return;
    }
    char date[20];
    format_date(cal->date, date, sizeof(date));
    snprintf(line, sizeof(line), "CO2 calibrated: %s", date);
    canvas_draw_str(canvas, 2, 24, line);
    snprintf(
        line,
        sizeof(line),
        "Reference: %u ppm%s",
        cal->ppm,
        cal->ppm == NETATMO_FRESH_AIR_PPM ? " (fresh air)" : "");
    canvas_draw_str(canvas, 2, 34, line);
    snprintf(line, sizeof(line), "at raw value: %lu", (unsigned long)cal->raw);
    canvas_draw_str(canvas, 2, 43, line);
    /* calibrate_auto() waits until it is more than CO2_CAL_DAYS days old. */
    uint32_t due = netatmo_time(
        cal->date / 10000, cal->date / 100 % 100, cal->date % 100 + CO2_CAL_DAYS + 1, 0, 0, 0);
    netatmo_time_format(due, date, sizeof(date));
    snprintf(line, sizeof(line), "Automatic from: %.10s", date);
    canvas_draw_str(canvas, 2, 53, line);
    if(cal->checked) {
        format_date(cal->checked, date, sizeof(date));
    } else {
        snprintf(date, sizeof(date), "none");
    }
    snprintf(line, sizeof(line), "Last failed try: %s", date);
    canvas_draw_str(canvas, 2, 63, line);
}

/* Highest, average and lowest value, and when */
static void draw_report_metric(
    Canvas* canvas,
    const App* app,
    const NetatmoReportModule* module,
    NetatmoMetric metric) {
    static const char* const titles[] = {"Temperature", "CO2", "Humidity", "Wind speed"};
    static const char* const units[] = {"C", "ppm", "%", "km/h"};
    static const char* const names[] = {"max", "avg", "min"};
    const NetatmoStats* stats = &module->stats[metric];
    const int32_t values[] = {stats->max, netatmo_stats_average(stats), stats->min};
    const uint32_t times[] = {stats->max_time, 0, stats->min_time};
    bool fahrenheit = metric == NetatmoMetricTemp && app->fahrenheit;
    char line[40];
    snprintf(line, sizeof(line), "%s, %s", titles[metric], fahrenheit ? "F" : units[metric]);
    canvas_draw_str(canvas, 2, 24, line);
    for(uint8_t i = 0; i < 3; ++i) {
        uint8_t y = 37 + i * 12;
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 2, y, names[i]);
        if(times[i]) {
            netatmo_time_pretty(times[i], false, line, sizeof(line));
            canvas_draw_str_aligned(canvas, 126, y, AlignRight, AlignBottom, line);
        }
        canvas_set_font(canvas, FontPrimary);
        format_metric(metric, values[i], app->fahrenheit, false, line, sizeof(line));
        canvas_draw_str(canvas, 26, y, line);
    }
}

/* One dot for each page, the current one larger.  This place is free on all pages. */
static void draw_report_dots(Canvas* canvas, const NetatmoReportModule* module, uint8_t current) {
    uint8_t x = 124;
    for(uint8_t page = ReportPageCount; page > 0; --page) {
        if(!report_has_page(module, page - 1)) continue;
        if(page - 1 == current) {
            canvas_draw_box(canvas, x, 40, 3, 3);
        } else {
            canvas_draw_dot(canvas, x + 1, 41);
        }
        x -= 5;
    }
}

void draw_report(Canvas* canvas, void* context) {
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
    } else if(!app->report_module) {
        draw_report_overview(canvas, app);
    } else {
        const NetatmoReportModule* module = &report->modules[app->report_module - 1];
        uint8_t page = app->report_page;
        snprintf(line, sizeof(line), "%08lX", (unsigned long)module->id);
        canvas_draw_str(canvas, 2, 10, line);
        canvas_set_font(canvas, FontSecondary);
        snprintf(
            line,
            sizeof(line),
            "%s %u/%u%s",
            netatmo_kind_name(module->kind),
            app->report_module,
            report->count,
            report->full ? "+" : "");
        canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, line);
        canvas_draw_line(canvas, 0, 13, 127, 13);
        if(page != ReportPageSummary) draw_report_dots(canvas, module, page);
        if(page == ReportPageSummary) {
            draw_report_summary(canvas, module);
        } else if(page == ReportPageCalibration) {
            draw_report_calibration(canvas, app, module);
        } else {
            draw_report_metric(canvas, app, module, page - ReportPageMetric);
        }
    }
    furi_mutex_release(app->mutex);
}

bool report_input_callback(InputEvent* event, void* context) {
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
        /* The overview comes first. */
        uint8_t screens = count + 1;
        uint8_t module = app->report_module;
        uint8_t page = app->report_page;
        if(event->key == InputKeyUp) module = (module + screens - 1) % screens;
        if(event->key == InputKeyDown) module = (module + 1) % screens;
        if(module) {
            const NetatmoReportModule* shown = &app->report->modules[module - 1];
            if(event->key == InputKeyRight) {
                do {
                    page++;
                } while(page < ReportPageCount && !report_has_page(shown, page));
                if(page == ReportPageCount) page = app->report_page;
            }
            if(event->key == InputKeyLeft && page) {
                do {
                    page--;
                } while(!report_has_page(shown, page));
            }
            /* The same page of another module, if it has that */
            if(!report_has_page(shown, page)) page = ReportPageSummary;
        } else {
            page = ReportPageSummary;
        }
        app->report_module = module;
        app->report_page = page;
    }
    furi_mutex_release(app->mutex);
    refresh_view(app->view_report);
    return true;
}

static const uint8_t trend_hours[] = {1, 3, 6, 12, 24};

/* (Re)load the selected module if it or the time span changed, soon after a new
 * reading of it was saved, or if the graph can move on by a column. */
void trend_update(App* app) {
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

void trend_open(App* app) {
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

void trend_close(App* app) {
    history_stop(app);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    NetatmoTrend* trends[] = {app->trend, app->trend_new};
    app->trend = NULL;
    app->trend_new = NULL;
    furi_mutex_release(app->mutex);
    free(trends[0]);
    free(trends[1]);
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

void draw_trend(Canvas* canvas, void* context) {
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

bool trend_input_callback(InputEvent* event, void* context) {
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
