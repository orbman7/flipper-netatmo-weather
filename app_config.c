/* Config screen, and deleting old data. */
#include "app.h"

#include <notification/notification_messages.h>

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

static void config_show_saver(VariableItem* item, uint8_t index) {
    static const char* const names[SAVER_COUNT] = {"Off", "30 s", "2 min"};
    variable_item_set_current_value_text(item, names[index]);
}

static void config_saver_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->saver_index = variable_item_get_current_value_index(item);
    config_show_saver(item, app->saver_index);
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
}

static void config_region_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->region_us = variable_item_get_current_value_index(item) == 1;
    app->retune = true;
    variable_item_set_current_value_text(item, app->region_us ? "US 916" : "EU 868");
    if(!config_save(app)) notification_message(app->notifications, &sequence_error);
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
void prune_at_start(App* app) {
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
    app->prune_all = false;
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

/* All CSV files and CO2 calibrations.  The settings stay. */
static void history_ask(App* app) {
    uint32_t files = prune_csv(PRUNE_ALL, false);
    app->prune_all = true;
    snprintf(
        app->prune_text,
        sizeof(app->prune_text),
        "CSV files: %lu\nCO2 calibrations: %u\nThis cannot be undone.",
        (unsigned long)files,
        app->co2_cal_count);
    dialog_ex_set_header(app->prune_dialog, "Delete all history?", 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(app->prune_dialog, app->prune_text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->prune_dialog, "Cancel");
    dialog_ex_set_right_button_text(
        app->prune_dialog, files || app->co2_cal_count ? "Delete" : NULL);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdPrune);
}

static bool history_delete(App* app) {
    scan_stop(app); /* a file being read cannot be deleted */
    /* Nor one being written.  That can take long, so do not wait forever. */
    if(furi_mutex_acquire(app->sd_mutex, furi_ms_to_ticks(1000)) != FuriStatusOk) return false;
    uint32_t failed = prune_csv(PRUNE_ALL, true);
    furi_mutex_release(app->sd_mutex);
    FURI_LOG_I(TAG, "history deleted, %lu files left", (unsigned long)failed);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(!failed) app->csv_rows = 0;
    app->co2_cal_count = 0;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        update_co2(app, &app->sensors[i]);
    }
    furi_mutex_release(app->mutex);
    return co2_cal_save(app) && !failed;
}

void prune_result(DialogExResult result, void* context) {
    App* app = context;
    if(app->prune_all && result == DialogExResultRight) {
        notification_message(
            app->notifications, history_delete(app) ? &sequence_success : &sequence_error);
        config_open(app, 0); /* the list of modules can be shorter now */
        return;
    } else if(result == DialogExResultRight) {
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
    if(index == ConfigItemBlocked) config_ask_unblock(app);
    if(index == ConfigItemPrune) prune_ask(app);
    if(index == ConfigItemHistory) report_open(app);
    if(index == ConfigItemDelete) history_ask(app);
    if(index == ConfigItemAbout) view_dispatcher_switch_to_view(app->dispatcher, ViewIdAbout);
    if(index != ConfigItemCalibrate) return;
    if(app->indoor_count) {
        calibrate_open(
            app,
            app->indoor_ids[variable_item_get_current_value_index(app->config_module)],
            false);
    } else {
        notification_message(app->notifications, &sequence_error);
    }
}

/* Offers the indoor modules in the list, starting at the selected one, and other
 * calibrated ones, so that their calibration can be deleted.  With an ID it starts at
 * that one. */
void config_open(App* app, uint32_t id) {
    uint8_t current = 0;
    app->indoor_count = 0;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        if(app->sensors[i].data.kind != NetatmoKindIndoor) continue;
        if(i == app->selected) current = app->indoor_count;
        app->indoor_ids[app->indoor_count++] = app->sensors[i].data.id;
    }
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(is_blocked(app, app->co2_cal[i].id)) continue;
        uint8_t j = 0;
        while(j < app->indoor_count && app->indoor_ids[j] != app->co2_cal[i].id)
            j++;
        if(j == app->indoor_count) app->indoor_ids[app->indoor_count++] = app->co2_cal[i].id;
    }
    furi_mutex_release(app->mutex);
    for(uint8_t i = 0; i < app->indoor_count; ++i) {
        if(app->indoor_ids[i] == id) current = i;
    }
    variable_item_set_values_count(app->config_module, app->indoor_count ? app->indoor_count : 1);
    variable_item_set_current_value_index(app->config_module, current);
    config_show_module(app);
    config_show_blocked(app, true);
    prune_reset(app);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdConfig);
}

static uint32_t config_back(void* context) {
    UNUSED(context);
    return ViewIdMain;
}

VariableItemList* config_list_alloc(App* app) {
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
    item = variable_item_list_add(list, "Screensaver", SAVER_COUNT, config_saver_changed, app);
    variable_item_set_current_value_index(item, app->saver_index);
    config_show_saver(item, app->saver_index);
    app->config_blocked = variable_item_list_add(list, "Blocked", 1, config_blocked_changed, app);
    app->config_prune =
        variable_item_list_add(list, "Purge after", PRUNE_COUNT, prune_changed, app);
    prune_reset(app);
    item = variable_item_list_add(list, "History report", 1, NULL, app);
    variable_item_set_current_value_text(item, "OK");
    item = variable_item_list_add(list, "Delete history", 1, NULL, app);
    variable_item_set_current_value_text(item, "OK");
    item = variable_item_list_add(list, "About", 1, NULL, app);
    variable_item_set_current_value_text(item, FAP_VERSION);
    variable_item_list_set_enter_callback(list, config_enter, app);
    view_set_previous_callback(variable_item_list_get_view(list), config_back);
    return list;
}
