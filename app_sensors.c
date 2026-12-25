/* The list of received devices. */
#include "app.h"

#include <notification/notification_messages.h>

/* Modules check in every few seconds even when their readings are not received,
 * so a module with readings is judged by the age of those. */
uint32_t sensor_age(const Sensor* sensor) {
    bool has_reading = sensor->data.fields & NetatmoFieldBattery;
    return furi_get_tick() - (has_reading ? sensor->last_reading : sensor->last_seen);
}

bool co2_is_high(const App* app, const Sensor* sensor) {
    return sensor->co2_ppm && sensor->co2_ppm >= app->co2_alert;
}

/* Call with app->mutex held. */
void update_co2(App* app, Sensor* sensor) {
    sensor->co2_ppm = 0;
    if(!(sensor->data.fields & NetatmoFieldCo2)) return;
    for(uint8_t i = 0; i < app->co2_cal_count; ++i) {
        if(app->co2_cal[i].id == sensor->data.id) {
            sensor->co2_ppm = netatmo_co2_ppm(&app->co2_cal[i], sensor->data.co2_raw);
        }
    }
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

/* Insert a device into its part of the list: first the active devices, then the silent
 * ones, each part grouped by station.  The same device stays selected, also on its
 * open detail page, unless the cursor shall stay at the top.  The caller holds the mutex
 * and made sure that there is room. */
static Sensor* insert_sensor(App* app, const Sensor* added, bool stay_at_top) {
    const NetatmoReading* list[SENSOR_MAX];
    uint8_t first = 0;
    uint8_t count = 0;
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        if(app->sensors[i].silent == added->silent) {
            list[count++] = &app->sensors[i].data;
        } else if(added->silent) {
            first++;
        }
    }
    uint8_t pos = first + netatmo_list_position(list, count, &added->data);
    for(uint8_t i = app->sensor_count; i > pos; --i)
        app->sensors[i] = app->sensors[i - 1];
    if(app->sensor_count > 0 && pos <= app->selected && !stay_at_top) app->selected++;
    app->sensor_count++;
    app->sensors[pos] = *added;
    return &app->sensors[pos];
}

/* In the list, a cursor at the top stays there, so that active devices stay in sight.
 * A device that the user picked further down stays selected. */
static bool cursor_at_top(const App* app) {
    return app->list_shown && app->selected == 0 && !app->picked;
}

/* Move devices that fell silent down, and those heard again up. */
void arrange_sensors(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t now = furi_get_tick();
    for(uint8_t i = 0; i < app->sensor_count;) {
        bool silent = now - app->sensors[i].last_seen > SILENT_MS;
        if(app->sensors[i].silent == silent) {
            i++;
            continue;
        }
        Sensor moved = app->sensors[i];
        bool top = cursor_at_top(app);
        bool follow = app->selected == i && !top;
        moved.silent = silent;
        remove_sensor_at(app, i);
        const Sensor* sensor = insert_sensor(app, &moved, top);
        if(follow) app->selected = sensor - app->sensors;
        i = 0; /* the others have moved */
    }
    furi_mutex_release(app->mutex);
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

bool apply_frame(App* app, const RxFrame* frame) {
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
        bool top = cursor_at_top(app);
        if(app->sensor_count >= SENSOR_MAX) remove_sensor_at(app, oldest_sensor(app));
        Sensor added = {.used = true, .data = *in};
        sensor = insert_sensor(app, &added, top);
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
     * every third value or so is far too low.  The best of the last ones counts. */
    if(is_new) {
        for(uint8_t i = 0; i < RSSI_FRAMES; ++i)
            sensor->rssi_frames[i] = frame->rssi;
    }
    sensor->rssi_frames[sensor->frames % RSSI_FRAMES] = frame->rssi;
    sensor->rssi = frame->rssi;
    for(uint8_t i = 0; i < RSSI_FRAMES; ++i) {
        if(sensor->rssi_frames[i] > sensor->rssi) sensor->rssi = sensor->rssi_frames[i];
    }
    sensor->last_seen = furi_get_tick();
    if(in->raw[0] >= NETATMO_LEN_TEMP_HUM) sensor->last_long = sensor->last_seen;
    if(in->fields & NetatmoFieldBattery) sensor->last_reading = sensor->last_seen;
    if(in->fields & NetatmoFieldCo2) {
        sensor->last_co2 = sensor->last_seen;
        sensor->co2_samples[sensor->co2_next] =
            (NetatmoCo2Sample){.time = sensor->last_seen, .raw = in->co2_raw};
        sensor->co2_next = (sensor->co2_next + 1) % CO2_SAMPLES;
    }
    sensor->frames++;
    app->frames_total++;

    furi_mutex_release(app->mutex);
    arrange_sensors(app);
    return is_new;
}

/* True every 10 minutes for a base station that is in the list, so not for noise. */
bool base_row_due(App* app, uint32_t id) {
    bool due = false;
    uint32_t now = furi_get_tick();
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        Sensor* sensor = &app->sensors[i];
        if(sensor->data.id != id) continue;
        due = !sensor->last_row || now - sensor->last_row >= BASE_ROW_MS;
        if(due) sensor->last_row = now ? now : 1;
    }
    furi_mutex_release(app->mutex);
    return due;
}

/* The system volume applies. */
static const NotificationSequence sequence_co2_beep = {
    &message_note_c7,
    &message_delay_100,
    &message_sound_off,
    NULL,
};

/* Called for each CO2 frame: beeps if the level is high. */
void co2_alarm(App* app, uint32_t id) {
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

/* A reading that looks like one of an outdoor module can come from an indoor one with
 * nearly empty batteries.  That one was seen as an indoor module before. */
void correct_kind(const App* app, NetatmoReading* reading) {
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

void clear_sensors(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    memset(app->sensors, 0, sizeof(app->sensors));
    app->sensor_count = 0;
    app->selected = 0;
    app->picked = false;
    app->frames_total = 0;
    memset(app->unconfirmed, 0, sizeof(app->unconfirmed));
    furi_mutex_release(app->mutex);
}

void remove_device(App* app, uint32_t id) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(uint8_t i = 0; i < app->sensor_count; ++i) {
        if(app->sensors[i].data.id != id) continue;
        remove_sensor_at(app, i);
        app->picked = app->selected > 0;
        break;
    }
    furi_mutex_release(app->mutex);
}

void select_previous(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0) {
        app->selected = (app->selected + app->sensor_count - 1) % app->sensor_count;
        app->picked = app->selected > 0;
    }
    furi_mutex_release(app->mutex);
}

void select_next(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->sensor_count > 0) {
        app->selected = (app->selected + 1) % app->sensor_count;
        app->picked = app->selected > 0;
    }
    furi_mutex_release(app->mutex);
}

void cycle_list_reading(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->list_reading = (app->list_reading + 1) % ListReadingCount;
    furi_mutex_release(app->mutex);
}

/* One step back towards the first reading.  False if the list already shows it, or
 * if it is empty and looks the same for all of them. */
bool previous_list_reading(App* app) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    bool moved = app->list_reading > 0 && app->sensor_count > 0;
    if(moved) app->list_reading--;
    furi_mutex_release(app->mutex);
    return moved;
}
