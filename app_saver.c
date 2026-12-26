/* Screensaver: the temperature or CO2 level in large digits when no key was pressed for a
 * while. */
#include "app.h"

/* The shown module only changes for one that is this much stronger, so that two at
 * the same distance do not take turns. */
#define SAVER_STRONGER_DB 6

#define DIGIT_TOP    7
#define DIGIT_HEIGHT 50
#define DIGIT_WIDTH  25 /* less if the number does not fit */
#define DIGIT_LINE   7
#define DIGIT_GAP    4
#define TEMP_WIDTH   10 /* of the unit */
#define CO2_WIDTH    20

/* An older value is never shown. */
#define SAVER_MAX_AGE_MS (15 * 60 * 1000)

static bool has_recent_temp(const Sensor* sensor) {
    return (sensor->data.fields & NetatmoFieldTemp) &&
           furi_get_tick() - sensor->last_reading <= SAVER_MAX_AGE_MS;
}

/* The nearest outdoor module, by its signal as in "Locate module", or the nearest other
 * one if no outdoor module is in reach.  NULL if there is no recent temperature.  While
 * the usual module is silent, another one takes its place, but only until it is heard
 * again.  The caller holds the mutex. */
static const Sensor* nearest_temp(App* app) {
    bool usual_silent = false;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(sensor->data.id == app->saver_usual_id) usual_silent = !has_recent_temp(sensor);
    }
    uint32_t preferred = usual_silent ? app->saver_id : app->saver_usual_id;
    const Sensor* best = NULL;
    int best_score = 0;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(!has_recent_temp(sensor)) continue;
        int score = sensor->rssi;
        if(sensor->data.kind == NetatmoKindOutdoor) score += 1000;
        if(sensor->data.id == preferred) score += SAVER_STRONGER_DB;
        if(!best || score > best_score) {
            best = sensor;
            best_score = score;
        }
    }
    app->saver_id = best ? best->data.id : 0;
    if(!usual_silent) app->saver_usual_id = app->saver_id;
    return best;
}

/* The highest recent CO2 level of all calibrated modules in ppm, 0 if there is none.  The
 * caller holds the mutex. */
static uint16_t highest_co2(const App* app) {
    uint16_t highest = 0;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        const Sensor* sensor = &app->sensors[i];
        if(furi_get_tick() - sensor->last_co2 > SAVER_MAX_AGE_MS) continue;
        /* 0 without a calibration */
        if(sensor->co2_ppm > highest) highest = sensor->co2_ppm;
    }
    return highest;
}

/* What to show for the current list screen.  False if there is nothing. */
static bool saver_text(App* app, char* text, size_t size, bool* co2) {
    bool found = false;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    *co2 = app->list_reading == ListReadingCo2;
    if(*co2) {
        uint16_t ppm = highest_co2(app);
        found = ppm != 0;
        snprintf(text, size, "%u", ppm);
    } else if(app->list_reading == ListReadingValue) {
        const Sensor* sensor = nearest_temp(app);
        found = sensor != NULL;
        float temp = found ? sensor->data.temp_c : 0;
        if(app->fahrenheit) temp = netatmo_fahrenheit(temp);
        if(temp > -0.05f && temp < 0) temp = 0; /* not "-0.0" */
        snprintf(text, size, "%.1f", (double)temp);
    }
    furi_mutex_release(app->mutex);
    return found;
}

static uint8_t char_width(char c, uint8_t digit_width) {
    if(c == '.' || c == '1') return DIGIT_LINE;
    if(c == '-') return digit_width / 2 + 1;
    return digit_width;
}

static uint8_t text_width(const char* text, uint8_t digit_width) {
    uint8_t width = 0;
    for(const char* c = text; *c; ++c)
        width += char_width(*c, digit_width) + DIGIT_GAP;
    return width;
}

/* A digit of seven segments; also '-' and '.' */
static void draw_char(Canvas* canvas, uint8_t x, char c, uint8_t width) {
    /* Bits: top, upper right, lower right, bottom, lower left, upper left, middle */
    static const uint8_t segments[] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
    const uint8_t half = (DIGIT_HEIGHT + DIGIT_LINE) / 2;
    const uint8_t middle = DIGIT_TOP + (DIGIT_HEIGHT - DIGIT_LINE) / 2;
    const uint8_t bottom = DIGIT_TOP + DIGIT_HEIGHT - DIGIT_LINE;
    if(c == '.') {
        canvas_draw_rbox(canvas, x, bottom, DIGIT_LINE, DIGIT_LINE, 2);
        return;
    }
    uint8_t on = c == '-' ? 0x40 : c >= '0' && c <= '9' ? segments[c - '0'] : 0;
    uint8_t right = x + width - DIGIT_LINE;
    if(on & 0x01) canvas_draw_rbox(canvas, x, DIGIT_TOP, width, DIGIT_LINE, 2);
    if(on & 0x40) canvas_draw_rbox(canvas, x, middle, width, DIGIT_LINE, 2);
    if(on & 0x08) canvas_draw_rbox(canvas, x, bottom, width, DIGIT_LINE, 2);
    if(on & 0x20) canvas_draw_rbox(canvas, x, DIGIT_TOP, DIGIT_LINE, half, 2);
    if(on & 0x02) canvas_draw_rbox(canvas, right, DIGIT_TOP, DIGIT_LINE, half, 2);
    if(on & 0x10) canvas_draw_rbox(canvas, x, middle, DIGIT_LINE, half + 1, 2);
    if(on & 0x04) canvas_draw_rbox(canvas, right, middle, DIGIT_LINE, half + 1, 2);
}

static void saver_draw(Canvas* canvas, void* context) {
    App* app = context;
    char text[12];
    bool co2;
    canvas_clear(canvas);
    if(!saver_text(app, text, sizeof(text), &co2)) return; /* about to be hidden */
    canvas_set_color(canvas, ColorBlack);
    uint8_t unit_width = co2 ? CO2_WIDTH : TEMP_WIDTH;
    uint8_t digit_width = DIGIT_WIDTH;
    while(text_width(text, digit_width) + unit_width > 128)
        digit_width--;
    uint8_t x = (128 - text_width(text, digit_width) - unit_width) / 2;
    for(const char* c = text; *c; ++c) {
        uint8_t width = char_width(*c, digit_width);
        draw_char(canvas, x, *c, width);
        x += width + DIGIT_GAP;
    }
    if(co2) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, x, DIGIT_TOP + 7, "CO2");
        canvas_draw_str(canvas, x, DIGIT_TOP + 17, "ppm");
        return;
    }
    canvas_draw_circle(canvas, x + 2, DIGIT_TOP + 2, 2);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, x, DIGIT_TOP + 17, app->fahrenheit ? "F" : "C");
}

/* Any key only ends the screensaver.  The rest of this key press comes here as well, as
 * the system sends it to where it began, so the screen below does not react. */
static void saver_input(InputEvent* event, void* context) {
    App* app = context;
    if(event->type != InputTypePress) return;
    app->last_input = furi_get_tick();
    view_dispatcher_send_custom_event(app->dispatcher, EVENT_WAKE);
}

/* Sees the keys of all screens. */
static void input_seen(const void* message, void* context) {
    UNUSED(message);
    ((App*)context)->last_input = furi_get_tick();
}

/* Called regularly: shows the screensaver when it is time, and hides it.  It only starts
 * from the list with temperatures or CO2, and only while there is a value to show. */
void saver_update(App* app) {
    uint32_t last = app->last_input; /* first: it can change meanwhile */
    uint32_t idle = furi_get_tick() - last;
    uint32_t after = furi_ms_to_ticks(saver_seconds[app->saver_index] * 1000);
    char text[12];
    bool co2;
    bool show = app->list_shown && after && idle >= after &&
                saver_text(app, text, sizeof(text), &co2);
    if(show == app->saver_shown) return;
    app->saver_shown = show;
    view_port_enabled_set(app->saver, show);
}

/* It lies above the list, which stays as it is. */
void saver_start(App* app) {
    app->last_input = furi_get_tick();
    app->saver = view_port_alloc();
    view_port_draw_callback_set(app->saver, saver_draw, app);
    view_port_input_callback_set(app->saver, saver_input, app);
    view_port_enabled_set(app->saver, false);
    gui_add_view_port(app->gui, app->saver, GuiLayerFullscreen);
    app->input_events = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_subscription = furi_pubsub_subscribe(app->input_events, input_seen, app);
}

void saver_stop(App* app) {
    furi_pubsub_unsubscribe(app->input_events, app->input_subscription);
    furi_record_close(RECORD_INPUT_EVENTS);
    gui_remove_view_port(app->gui, app->saver);
    view_port_free(app->saver);
}
