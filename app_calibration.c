/* CO2 calibration, by hand in Config or automatic. */
#include "app.h"

#include <notification/notification_messages.h>

static void fresh_air_line(const char* line, void* context) {
    NetatmoRecord record;
    if(netatmo_record_parse(line, &record)) netatmo_fresh_air_add(context, &record);
}

/* Raw CO2 signal of the lowest level of a module in the files from first to last
 * days ago; 0 is today.  0 if there is none. */
static uint32_t csv_fresh_air(App* app, uint32_t id, uint8_t first, uint8_t last) {
    NetatmoFreshAir search = {.id = id};
    DateTime day;
    furi_hal_rtc_get_datetime(&day);
    uint32_t timestamp = datetime_datetime_to_timestamp(&day);
    /* The oldest first */
    for(uint8_t i = last + 1; i > first && !app->scan_cancel; --i) {
        char path[48];
        datetime_timestamp_to_datetime(timestamp - (i - 1) * SECONDS_PER_DAY, &day);
        csv_path(&day, path, sizeof(path));
        csv_feed(app, path, 0, &app->scan_cancel, fresh_air_line, &search);
    }
    return search.raw;
}

static int32_t scan_thread_callback(void* context) {
    App* app = context;
    app->scan_raw = csv_fresh_air(app, app->scan_id, app->scan_first, app->scan_last);
    app->scan_busy = false; /* scan_finish() is next */
    return 0;
}

void scan_stop(App* app) {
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

/* Take the lowest recent CO2 level of a module as fresh air: from the CSV files of
 * the last days, or the current value if they have none.  Refused if that level is far
 * above fresh air by the current calibration: the room was not aired then.  A
 * new module has nothing to judge by, so the question asks for it. */
static void calibrate_answer(App* app, uint32_t id, uint32_t raw) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const NetatmoReading* data = &app->sensors[i].data;
        if(!raw && data->id == id && (data->fields & NetatmoFieldCo2)) raw = data->co2_raw;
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
}

/* The answer follows when the files have been searched. */
static void calibrate_ask_fresh(App* app, uint32_t id) {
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
    dialog_ex_set_right_button_text(app->calibrate_dialog, NULL);
    scan_start(app, id, 0, CO2_CAL_DAYS - 1, false);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrate);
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

/* Called for each CO2 frame.  There is no less CO2 than in fresh air, so a value below
 * that becomes the new calibration at once. */
void calibrate_low(App* app, uint32_t id, uint32_t raw) {
    const NetatmoCo2Cal* cal = calibration_find(app, id);
    if(!cal || !netatmo_co2_below_fresh_air(cal, raw)) return;
    uint16_t ppm = netatmo_co2_ppm(cal, raw);
    bool saved = calibration_store(
        app, (NetatmoCo2Cal){.id = id, .raw = raw, .ppm = NETATMO_FRESH_AIR_PPM});
    FURI_LOG_I(
        TAG,
        "%08lX %u ppm is below fresh air: recalibrated%s",
        (unsigned long)id,
        ppm,
        saved ? "" : ", cannot save");
}

/* Called for each CO2 frame.  Today is left out: during an airing the level may
 * still be falling.  If a search is running, the next frame tries again. */
void calibrate_auto(App* app, uint32_t id) {
    if(app->scan_thread) return;
    uint8_t days = calibrate_due(app, id);
    if(days) scan_start(app, id, 1, days, true);
}

/* Called regularly: uses the result of a finished search. */
void scan_finish(App* app) {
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

static void calibrate_show(App* app, const char* left, const char* right) {
    snprintf(
        app->calibrate_header,
        sizeof(app->calibrate_header),
        "CO2 %08lX",
        (unsigned long)app->co2_new.id);
    dialog_ex_set_header(
        app->calibrate_dialog, app->calibrate_header, 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(
        app->calibrate_dialog, app->calibrate_text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->calibrate_dialog, left);
    dialog_ex_set_right_button_text(app->calibrate_dialog, right);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrate);
}

/* The current calibration of a module, NULL if it has none */
const NetatmoCo2Cal* calibration_find(const App* app, uint32_t id) {
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id == id) return &app->co2_cal[i];
    }
    return NULL;
}

static void calibrate_ask_delete(App* app) {
    const NetatmoCo2Cal* cal = calibration_find(app, app->co2_new.id);
    if(!cal) return;
    app->co2_delete = true;
    char date[16];
    format_date(cal->date, date, sizeof(date));
    snprintf(
        app->calibrate_text,
        sizeof(app->calibrate_text),
        "Delete the calibration of\n%s (%u ppm)?\nThen only raw is shown.",
        date,
        cal->ppm);
    calibrate_show(app, "Cancel", "Delete");
}

/* The value from the Netatmo app was entered: compare and confirm it. */
static void calibrate_number_result(void* context, int32_t number) {
    App* app = context;
    app->co2_new.raw = app->co2_match.raw;
    app->co2_new.ppm = (uint16_t)number;
    char now[24] = "not calibrated";
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id != app->co2_new.id) continue;
        snprintf(now, sizeof(now), "%u ppm", netatmo_co2_ppm(&app->co2_cal[i], app->co2_new.raw));
    }
    /* A lower signal means more CO2. */
    int spread = netatmo_co2_ppm(&app->co2_new, app->co2_match.lowest) -
                 netatmo_co2_ppm(&app->co2_new, app->co2_match.highest);
    snprintf(
        app->calibrate_text,
        sizeof(app->calibrate_text),
        "Netatmo: %u ppm\nThis app: %s\n%s",
        app->co2_new.ppm,
        now,
        spread > CO2_STEADY_PPM ? "Changing fast. Set anyway?" : "Use the Netatmo value?");
    calibrate_show(app, "Cancel", "Set");
}

/* The readings to compare with are taken now, as typing takes a while. */
static void calibrate_ask_number(App* app) {
    bool found = false;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(sensor->data.id != app->co2_new.id) continue;
        found =
            netatmo_co2_match(sensor->co2_samples, CO2_SAMPLES, furi_get_tick(), &app->co2_match);
    }
    furi_mutex_release(app->mutex);
    if(!found) {
        snprintf(
            app->calibrate_text,
            sizeof(app->calibrate_text),
            "No recent CO2 reading.\nKeep the app open for a\nfew minutes and try again.");
        calibrate_show(app, "Back", NULL);
        return;
    }
    number_input_set_header_text(app->calibrate_number, "CO2 ppm in Netatmo app");
    number_input_set_result_callback(
        app->calibrate_number, calibrate_number_result, app, 0, CO2_ENTER_MIN, CO2_ENTER_MAX);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrateNumber);
}

enum {
    CalibrateFresh,
    CalibrateNumber,
    CalibrateDelete, /* only with a calibration */
};
static const char* const calibrate_options[] = {
    "Fresh air (420 ppm)",
    "Enter ppm value",
    "Delete calibration"};

/* What to do with the module chosen in Config or on its detail page */
void calibrate_open(App* app, uint32_t id, bool from_detail) {
    if(!app->scan_auto) scan_stop(app); /* its answer is for another module */
    app->calibrate_from_detail = from_detail;
    app->co2_new = (NetatmoCo2Cal){.id = id};
    app->calibrate_option = CalibrateFresh;
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrateMenu);
}

void draw_calibrate(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t id = app->co2_new.id;
    uint8_t selected = app->calibrate_option;
    const NetatmoCo2Cal* found = calibration_find(app, id);
    NetatmoCo2Cal cal = {0};
    if(found) cal = *found;
    furi_mutex_release(app->mutex);

    char line[40];
    snprintf(line, sizeof(line), "CO2 %08lX", (unsigned long)id);
    canvas_draw_str(canvas, 2, 10, line);
    canvas_draw_line(canvas, 0, 12, 127, 12);
    canvas_set_font(canvas, FontSecondary);
    if(found) {
        char date[16];
        format_date(cal.date, date, sizeof(date));
        snprintf(line, sizeof(line), "Calibrated: %s", date);
        canvas_draw_str(canvas, 2, 22, line);
        snprintf(line, sizeof(line), "%u ppm at raw %lu", cal.ppm, (unsigned long)cal.raw);
        canvas_draw_str(canvas, 2, 31, line);
    } else {
        canvas_draw_str(canvas, 2, 26, "Not calibrated yet");
    }
    draw_options(canvas, calibrate_options, found ? 3 : 2, selected);
}

bool calibrate_input_callback(InputEvent* event, void* context) {
    App* app = context;
    if(event->key == InputKeyBack) {
        if(event->type != InputTypeShort && event->type != InputTypeLong) return false;
        if(app->calibrate_from_detail) {
            refresh_view(app->view_detail);
            view_dispatcher_switch_to_view(app->dispatcher, ViewIdDetail);
        } else {
            /* A module that is not heard and has no calibration leaves the choice. */
            config_open(app, app->co2_new.id);
        }
        return true;
    }
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;
    uint8_t count = calibration_find(app, app->co2_new.id) ? 3 : 2;
    uint8_t option = app->calibrate_option;
    if(event->key == InputKeyUp) option = (option + count - 1) % count;
    if(event->key == InputKeyDown) option = (option + 1) % count;
    app->calibrate_option = option;
    refresh_view(app->view_calibrate);
    if(event->key != InputKeyOk || event->type != InputTypeShort) return true;

    if(!app->scan_auto) scan_stop(app); /* of a question left with Back */
    app->co2_new = (NetatmoCo2Cal){.id = app->co2_new.id};
    app->co2_delete = false;
    if(option == CalibrateFresh) calibrate_ask_fresh(app, app->co2_new.id);
    if(option == CalibrateNumber) calibrate_ask_number(app);
    if(option == CalibrateDelete) calibrate_ask_delete(app);
    return true;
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

void calibrate_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultCenter) return;
    if(result == DialogExResultRight) {
        if(app->co2_delete) {
            calibrate_delete(app);
            app->calibrate_option = CalibrateFresh; /* there is nothing to delete now */
        } else if(app->co2_new.raw) {
            calibrate_set(app);
        }
    }
    if(!app->scan_auto) scan_stop(app); /* the answer is no longer needed */
    refresh_view(app->view_calibrate);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdCalibrateMenu);
}
