/* Removing a device from the list, blocking and unblocking it. */
#include "app.h"

#include <notification/notification_messages.h>

bool is_blocked(const App* app, uint32_t id) {
    return netatmo_is_blocked(app->blocked, BLOCK_MAX, id);
}

/* Replaces one entry and saves the list: (0, id) blocks a device, (id, 0) unblocks it. */
static bool blocklist_replace(App* app, uint32_t from, uint32_t to) {
    for(uint8_t i = 0; i < BLOCK_MAX; ++i) {
        if(app->blocked[i] != from) continue;
        app->blocked[i] = to;
        return blocklist_save(app);
    }
    return false; /* full */
}

/* --- Questions --- */

static uint32_t back_to_main(void* context) {
    UNUSED(context);
    return ViewIdMain;
}

static uint32_t back_to_device(void* context) {
    UNUSED(context);
    return ViewIdDevice;
}

static uint32_t back_to_config(void* context) {
    UNUSED(context);
    return ViewIdConfig;
}

void ask_result(DialogExResult result, void* context) {
    App* app = context;
    if(result == DialogExResultCenter) return;
    bool yes = result == DialogExResultRight;
    uint32_t view = ViewIdMain;
    switch(app->ask) {
    case AskClearList:
        if(yes) clear_sensors(app);
        break;
    case AskBlock:
        if(yes) {
            bool ok = blocklist_replace(app, 0, app->device_id);
            if(is_blocked(app, app->device_id)) remove_device(app, app->device_id);
            notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
        } else {
            view = ViewIdDevice;
        }
        break;
    case AskUnblock:
        if(yes) {
            bool ok = blocklist_replace(app, app->device_id, 0);
            notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
            config_open(app, 0);
            return;
        }
        view = ViewIdConfig;
        break;
    }
    refresh_view(app->view_main);
    view_dispatcher_switch_to_view(app->dispatcher, view);
}

void ask_open(App* app, Ask ask) {
    static const struct {
        const char* header; /* followed by the ID and a question mark */
        const char* text;
        const char* yes;
        ViewNavigationCallback back;
    } asks[] = {
        [AskClearList] =
            {NULL,
             "It fills again with the next\nsignals. Saved data stays.",
             "Clear",
             back_to_main},
        [AskBlock] =
            {"Block",
             "Never shown or saved again,\nuntil unblocked in Config.",
             "Block",
             back_to_device},
        [AskUnblock] = {"Unblock", "It returns with its next\nsignals.", "Unblock", back_to_config},
    };
    app->ask = ask;
    if(asks[ask].header) {
        snprintf(
            app->ask_header,
            sizeof(app->ask_header),
            "%s %08lX?",
            asks[ask].header,
            (unsigned long)app->device_id);
    } else {
        snprintf(app->ask_header, sizeof(app->ask_header), "Clear the list?");
    }
    DialogEx* dialog = app->ask_dialog;
    dialog_ex_set_header(dialog, app->ask_header, 64, 4, AlignCenter, AlignTop);
    dialog_ex_set_text(dialog, asks[ask].text, 64, 33, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(dialog, "Cancel");
    dialog_ex_set_right_button_text(dialog, asks[ask].yes);
    view_set_previous_callback(dialog_ex_get_view(dialog), asks[ask].back);
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdClear);
}

/* --- Remove or block the device of the detail page --- */

enum {
    DeviceKeep, /* first: holding OK a little too long is easy */
    DeviceRemove,
    DeviceBlock,
    DeviceOptionCount,
};
static const char* const device_options[] = {
    "Keep it",
    "Remove until its next signal",
    "Block permanently"};

void device_open(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->device_id = app->selected < app->sensor_count ? app->sensors[app->selected].data.id : 0;
    furi_mutex_release(app->mutex);
    if(!app->device_id) return;
    app->device_option = DeviceKeep;
    view_dispatcher_switch_to_view(app->dispatcher, ViewIdDevice);
}

void draw_device(Canvas* canvas, void* context) {
    App* app = app_from_model(context);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);
    char line[24];
    snprintf(line, sizeof(line), "Remove %08lX?", (unsigned long)app->device_id);
    canvas_draw_str(canvas, 2, 10, line);
    canvas_draw_line(canvas, 0, 12, 127, 12);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 26, "Its saved data stays.");
    draw_options(canvas, device_options, DeviceOptionCount, app->device_option);
}

bool device_input_callback(InputEvent* event, void* context) {
    App* app = context;
    bool back = event->key == InputKeyBack;
    if(event->type != InputTypeShort && !(back && event->type == InputTypeLong)) return false;

    uint8_t option = app->device_option;
    if(event->key == InputKeyUp) option = (option + DeviceOptionCount - 1) % DeviceOptionCount;
    if(event->key == InputKeyDown) option = (option + 1) % DeviceOptionCount;
    app->device_option = option;
    refresh_view(app->view_device);
    if(back || (event->key == InputKeyOk && option == DeviceKeep)) {
        refresh_view(app->view_detail);
        view_dispatcher_switch_to_view(app->dispatcher, ViewIdDetail);
    } else if(event->key == InputKeyOk && option == DeviceRemove) {
        remove_device(app, app->device_id);
        refresh_view(app->view_main);
        view_dispatcher_switch_to_view(app->dispatcher, ViewIdMain);
    } else if(event->key == InputKeyOk) {
        ask_open(app, AskBlock);
    }
    return true;
}

/* --- Config: choose a blocked device, OK unblocks it --- */

static uint32_t config_blocked_id(const App* app, uint8_t index) {
    for(uint8_t i = 0; i < BLOCK_MAX; ++i) {
        if(app->blocked[i] && !index--) return app->blocked[i];
    }
    return 0;
}

void config_show_blocked(App* app, bool reset) {
    if(reset) {
        uint8_t count = 0;
        while(count < BLOCK_MAX && config_blocked_id(app, count))
            count++;
        variable_item_set_values_count(app->config_blocked, count ? count : 1);
        variable_item_set_current_value_index(app->config_blocked, 0);
    }
    uint32_t id =
        config_blocked_id(app, variable_item_get_current_value_index(app->config_blocked));
    char text[8] = "none";
    /* The last six digits, as for the CO2 calibration */
    if(id) snprintf(text, sizeof(text), "%06lX", (unsigned long)(id & 0xFFFFFF));
    variable_item_set_current_value_text(app->config_blocked, text);
}

void config_blocked_changed(VariableItem* item) {
    config_show_blocked(variable_item_get_context(item), false);
}

void config_ask_unblock(App* app) {
    uint32_t id =
        config_blocked_id(app, variable_item_get_current_value_index(app->config_blocked));
    if(!id) return;
    app->device_id = id;
    ask_open(app, AskUnblock);
}
