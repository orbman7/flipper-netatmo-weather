/* Receiver: CC1101 settings and the thread that reads it. */
#include "app.h"

/* Must come from the SDK: the CC1101 register file is not laid out in
 * ascending MDMCFG order, so hand-written addresses are easy to get wrong. */
#include <cc1101_regs.h>
#include "netatmo_protocol.h"
#include "netatmo_history.h"

#define FREQUENCY_EU 868950000u
/* Experimental, never tried with a US station.  The FCC filings give 916.0 to
 * 916.9 MHz: 916.0 for normal operation and 916.8 for pairing. */
#define FREQUENCY_US 916000000u

/* Modules talk every ~6 s, and send full readings about every 50 s. */
#define RATE_DWELL_MS   15000 /* nothing heard: try the next bit rate */
#define RATE_CONFIRM_MS 130000 /* short frames only: wait for a full reading */
#define RATE_HOLD_MS    300000 /* full readings received: stay */
#define STREAM_STALL_MS 3000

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

void radio_start(App* app) {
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

void radio_stop(App* app) {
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

const char* radio_rate_name(const App* app) {
    return bit_rates[app->rate].name;
}
