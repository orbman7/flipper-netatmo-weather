/*
 * Netatmo Weather Station receiver for Flipper Zero (868.95 MHz).
 *
 * Passively receives the 2-FSK link between a Netatmo base station and its
 * outdoor / indoor / wind modules with the internal CC1101 and shows the values.
 */
#include "app.h"

#include <notification/notification_messages.h>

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

static uint32_t quit_back(void* context) {
    UNUSED(context);
    return ViewIdMain;
}

static uint32_t calibrate_back(void* context) {
    UNUSED(context);
    return ViewIdCalibrateMenu;
}

static void quit_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultRight) view_dispatcher_stop(app->dispatcher);
    if(result == DialogExResultLeft) {
        view_dispatcher_switch_to_view(app->dispatcher, ViewIdMain);
    }
}

static DialogEx* quit_dialog_alloc(App* app) {
    DialogEx* dialog = dialog_alloc(app, quit_result);
    view_set_previous_callback(dialog_ex_get_view(dialog), quit_back);
    dialog_ex_set_header(dialog, "Close the app?", 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(
        dialog, "It only records readings\nwhile it is open.", 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(dialog, "Stay");
    dialog_ex_set_right_button_text(dialog, "Close");
    return dialog;
}

static uint32_t clear_back_to_detail(void* context) {
    UNUSED(context);
    return ViewIdDetail;
}

static void clear_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultCenter) return;
    bool clear = result == DialogExResultRight;
    if(clear && app->clear_one) remove_selected_sensor(app);
    if(clear && !app->clear_one) clear_sensors(app);
    bool to_detail = app->clear_one && !clear;
    refresh_view(to_detail ? app->view_detail : app->view_main);
    view_dispatcher_switch_to_view(app->dispatcher, to_detail ? ViewIdDetail : ViewIdMain);
}

/* Asks before clearing the list or removing the selected device: holding OK a
 * little too long is easy. */
void clear_ask(App* app, bool one) {
    DialogEx* dialog = app->clear_dialog;
    app->clear_one = one;
    dialog_ex_set_header(
        dialog, one ? "Remove this device?" : "Clear the list?", 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(
        dialog,
        one ? "It returns with its next\nsignals. Saved data stays." :
              "It fills again with the next\nsignals. Saved data stays.",
        64,
        33,
        AlignCenter,
        AlignCenter);
    dialog_ex_set_left_button_text(dialog, "Cancel");
    dialog_ex_set_right_button_text(dialog, one ? "Remove" : "Clear");
    view_set_previous_callback(dialog_ex_get_view(dialog), one ? clear_back_to_detail : quit_back);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdClear);
}

/* FAP_VERSION comes from application.fam. */
static Widget* about_alloc(void) {
    static const char* const lines[] = {
        "Receives and records Netatmo",
        "weather modules. Unofficial.",
        "github.com/orbman7/",
        "flipper-netatmo-weather",
    };
    static const uint8_t y[] = {17, 27, 42, 52};
    Widget* widget = widget_alloc();
    widget_add_string_element(
        widget, 64, 2, AlignCenter, AlignTop, FontPrimary, "Netatmo Weather " FAP_VERSION);
    for(uint8_t i = 0; i < COUNT_OF(lines); ++i) {
        widget_add_string_element(
            widget, 64, y[i], AlignCenter, AlignTop, FontSecondary, lines[i]);
    }
    view_set_previous_callback(widget_get_view(widget), dialog_back);
    return widget;
}

static void tick_event_callback(void* context) {
    App* app = context;
    scan_finish(app);
    prune_at_start(app);
    arrange_sensors(app);
    if(app->trend) trend_update(app);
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

static void list_enter(void* context) {
    ((App*)context)->list_shown = true;
}

static void list_exit(void* context) {
    ((App*)context)->list_shown = false;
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
    view_set_enter_callback(app->view_main, list_enter);
    view_set_exit_callback(app->view_main, list_exit);
    app->view_detail = create_view(app, draw_detail, detail_input_callback);
    app->view_report = create_view(app, draw_report, report_input_callback);
    app->view_trend = create_view(app, draw_trend, trend_input_callback);

    config_load(app);
    app->config_list = config_list_alloc(app);
    app->view_calibrate = create_view(app, draw_calibrate, calibrate_input_callback);
    app->calibrate_number = number_input_alloc();
    view_set_previous_callback(number_input_get_view(app->calibrate_number), calibrate_back);
    app->calibrate_dialog = dialog_alloc(app, calibrate_result);
    view_set_previous_callback(dialog_ex_get_view(app->calibrate_dialog), calibrate_back);
    app->prune_dialog = dialog_alloc(app, prune_result);
    app->quit_dialog = quit_dialog_alloc(app);
    app->clear_dialog = dialog_alloc(app, clear_result);
    app->about = about_alloc();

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
    view_dispatcher_add_view(app->dispatcher, ViewIdCalibrateMenu, app->view_calibrate);
    view_dispatcher_add_view(
        app->dispatcher, ViewIdCalibrateNumber, number_input_get_view(app->calibrate_number));
    view_dispatcher_add_view(app->dispatcher, ViewIdPrune, dialog_ex_get_view(app->prune_dialog));
    view_dispatcher_add_view(app->dispatcher, ViewIdQuit, dialog_ex_get_view(app->quit_dialog));
    view_dispatcher_add_view(app->dispatcher, ViewIdClear, dialog_ex_get_view(app->clear_dialog));
    view_dispatcher_add_view(app->dispatcher, ViewIdAbout, widget_get_view(app->about));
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
    view_dispatcher_remove_view(app->dispatcher, ViewIdCalibrateMenu);
    view_dispatcher_remove_view(app->dispatcher, ViewIdCalibrateNumber);
    view_dispatcher_remove_view(app->dispatcher, ViewIdPrune);
    view_dispatcher_remove_view(app->dispatcher, ViewIdQuit);
    view_dispatcher_remove_view(app->dispatcher, ViewIdClear);
    view_dispatcher_remove_view(app->dispatcher, ViewIdAbout);
    view_dispatcher_remove_view(app->dispatcher, ViewIdReport);
    view_dispatcher_remove_view(app->dispatcher, ViewIdTrend);
    view_free(app->view_main);
    view_free(app->view_detail);
    view_free(app->view_report);
    view_free(app->view_trend);
    variable_item_list_free(app->config_list);
    view_free(app->view_calibrate);
    number_input_free(app->calibrate_number);
    dialog_ex_free(app->calibrate_dialog);
    dialog_ex_free(app->prune_dialog);
    dialog_ex_free(app->quit_dialog);
    dialog_ex_free(app->clear_dialog);
    widget_free(app->about);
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
