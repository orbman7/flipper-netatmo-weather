# Netatmo Weather for Flipper Zero

![App icon](icon.png)

An unofficial app that receives the modules of a **Netatmo Weather Station** on
868.95 MHz with the Flipper's internal radio. It never transmits.

| Device | Shown |
| --- | --- |
| Outdoor module | temperature, humidity, battery, firmware |
| Additional indoor module | the same and CO2 (needs [calibration](#co2-calibration)) |
| Wind gauge | wind speed, direction, highest value received, battery, firmware |
| Base station | its ID and the modules it polls |
| Others, e.g. rain gauge | raw bytes, as their format is unknown |

The base station sends its own readings (temperature, CO2, noise, pressure) over
Wi-Fi, so the app cannot receive them.

Tested on a Flipper Zero with Momentum (API 87.1) and Unleashed 098 (API 88.39), with one
station and three modules. The wind gauge was only tested on a PC with a published frame.

## Usage

Download the `.fap` file for your firmware from
[Releases](https://github.com/orbman7/flipper-netatmo-weather/releases) and copy it
to `apps/Sub-GHz/` on the SD card, or [build it yourself](#build-and-test). On Unleashed,
use the file for the official firmware. The first full readings can take a few
minutes; until then a module shows `waiting`.

| Control | Action |
| --- | --- |
| Up/Down | Select a device |
| Right (list) | Next screen: temperature and humidity, CO2 overview, module status, [locate module](#locate-module) |
| Left (list) | Previous screen; from the first one, open [Config](#config) |
| OK / Back | Open details / go back; in the list, Back asks before closing the app |
| Right / Left (details) | Open [trends](#trends-and-history) / [CO2 calibration](#co2-calibration) of an indoor module |
| OK (trends) | Switch between 1, 3, 6, 12 and 24 hours |
| Hold OK (list) | Clear the list |
| Hold OK (details) | Remove the device until its next signal, or [block](#block-a-device) it |

Signs in the list:

- `O` outdoor, `I` indoor, `W` wind, `B` base, `M` module without a full reading
  yet, `?` unknown frame.
- Small clock: the reading is more than 10 minutes old.
- Small circle: a frame has just arrived. Radio symbol: a long one, such as a
  full reading.
- Battery and wireless symbol: battery level and how well the module probably
  hears its base station, as sent by the module. The levels follow Netatmo's limits.

Devices are grouped by station, and several stations can be in range. Devices not heard
for 5 minutes move below the active ones. Frames with impossible values are ignored.

### Locate module

The last screen of the list shows how well the Flipper receives each device: the longer
the bar, the closer it probably is. The arrow marks the strongest signal. Walk slowly, as
a new position can take half a minute to show.

### Block a device

A blocked device, for example a neighbour's module, is no longer shown or saved. Its
earlier readings stay in the CSV files. To unblock it, choose it under *Blocked* in Config
and press OK. The list of up to 32 IDs is kept in
`/ext/apps_data/netatmo_weather/blocked.txt`.

### Config

- **Temperature**: °C or °F. CSV files always use °C.
- **Frequency**: `EU 868`, or `US 916` (916.0 MHz). The US setting is
  **experimental and has never received a real station**; reports are welcome.
- **CO2 calib.**: see [CO2 calibration](#co2-calibration).
- **CO2 alert ppm**: CO2 values from this level on (default 1600) are highlighted.
- **CO2 beep**: beeps for each received value at or above that level.
- **Screensaver**: without a key press for 2 minutes (or 30 s, or `Off`) on the main
  screen, the list with temperatures, it shows the temperature from the outdoor module
  with the strongest signal at the Flipper in large digits. Without an outdoor module in
  reach, it takes the nearest other one. A temperature older than 15 minutes is never
  shown: another module takes its place until the usual one is heard again, and without
  any the list comes back. On the CO2 overview, it shows the highest CO2 level of the last
  15 minutes from all calibrated modules. Any key returns to the list.
- **Blocked**: [blocked devices](#block-a-device); OK unblocks the shown one.
- **History report**: see [Trends and history](#trends-and-history).
- **Purge after**: deletes CSV files and CO2 calibrations older than 7, 30, 90 or
  180 days for good, now and at each start. Off by default; press OK to confirm a
  new value.
- **Delete history**: deletes all CSV files and CO2 calibrations at once. The settings and
  blocked devices are kept.
- **About**: version and the address of this repository.

### Saved readings

While the app is open, it saves full readings to the SD card, one CSV file per
day: `/ext/apps_data/netatmo_weather/2026-12-23.csv`. Each base station gets a row every
10 minutes, with the numbers of its modules in the last column. If the file is in use, for
example while you copy it over USB, up to 32 readings wait and are saved later.

### Trends and history

**Trends** (Right on the detail page) are graphs of the saved values. The large
number is the latest value, the small ones are the lowest and highest. A dotted
line bridges a time without data.

The **history report** (in Config) starts with an overview: the time it covers and the
number of modules and blocked devices. Down goes to the modules, Right/Left to the pages of a module: its
first and last record and strongest signal, each kind of value with the times of the
highest and lowest one, and the CO2 calibration.

### CO2 calibration

Modules send CO2 as a raw number, so each one needs a reference point. In Config, choose
the module (last six digits of its ID) under *CO2 calib.* and press OK, or press Left on
its detail page. The screen shows its current calibration, if there is one, and
these options:

- **Enter ppm value** (more accurate): type the current value from the Netatmo app. That
  value can be up to 10 minutes old, so the app compares it with the average of the
  readings of the last 10 minutes. It works best while the level is steady.
- **Fresh air (420 ppm)**: the lowest level of the last 7 days counts as fresh air. Air
  the room well for at least 15 minutes before, while the app is open. The app refuses if
  that level is above 500 ppm by the current calibration. A new module has nothing to
  compare with: if its room was not aired, all its values will be much too low.
- **Delete calibration**: removes it, for example if it is wrong.

If a calibrated module sends a value below 420 ppm, the app takes that value as fresh air
and calibrates the module again at once, because air outside does not have less CO2.
After 7 days the app also repeats the calibration with fresh air by itself if the room was
aired, and otherwise keeps the old one.

## Protocol

```
AA AA .. | sync (2) | LEN (1) | payload (LEN bytes) | CRC (2)
```

2-FSK, about ±50 kHz deviation, no encryption. CRC-16 (polynomial `0x8005`, init
`0xFFFF`) over LEN and payload, high byte first. Offsets count from the LEN byte;
numbers are little-endian.

| Frame | LEN | Content |
| --- | --- | --- |
| all | | 1-4 ID, 5 status, 6 link signal (signed dB, `0x88` = none) |
| module status | `06` | nothing else |
| outdoor, indoor | `19` | 7-8 battery (2 mV outdoor, 1 mV indoor), 17 firmware, 22-23 temperature (signed, 0.1 °C), 25 humidity % |
| indoor with CO2 | `1E` | as above, 27-30 raw CO2 |
| wind | `31` | 7-8 battery (1 mV), 17 firmware, 25-28 two 315° components, 29-32 two 45° components (signed, 0.1 km/h) |
| base request | `08` | 1-4 base ID, then pairs of module number and a value of unknown meaning |

Found by testing or inferred, so not certain:

- **Sync word**: seems to differ per station, so the app accepts any and relies on
  the CRC. rtl_433 expects `E712`;
  [issue 3649](https://github.com/merbanan/rtl_433/issues/3649) shows `8E4B`.
- **Bit rate**: sources give 97.6, 100 and 117.6 kbit/s. The test station works best
  at 100.8 kbit/s and 868.99 MHz. The app starts there and then tries the others.
- **Indoor or outdoor**: both send the same frame. A raw battery value below 3500
  means outdoor.
- **Base or module**: the first ID byte is `00` for a base and `01` for a module.
- **CO2**: `ppm = (known_ppm + 2000) * exp(-0.0000451 * (raw - known_raw)) - 2000`.
  With a good reference point it is typically 25 to 45 ppm off Netatmo's values
  between 500 and 1900 ppm; higher levels are untested.
- **US frequency**: from the filings of the
  [station](https://fccid.io/N3A-NWS02IN) and the
  [outdoor module](https://fcc.report/FCC-ID/N3A-NWS03OUT). The rest is assumed to be
  as in Europe.

## Receiver design

As the sync word is unknown, the CC1101 delivers a continuous bit stream (no sync
detection, infinite packet length) and `netatmo_stream_feed()` looks for frames at
every bit position. When changing `app_radio.c`:

- Do not log or wait in the receiver thread: the FIFO overflows after 5 ms.
- Keep automatic frequency correction off: long runs of zeros drag it off the
  carrier.
- Never flush while receiving: `SFRX` outside IDLE leaves the CC1101 deaf.

## Build and test

Needs [ufbt](https://github.com/flipperdevices/flipperzero-ufbt) with the SDK that
matches your firmware's API version. It builds with the official SDK 1.5.1 (API 88.2)
and Momentum (API 87.1).

```bash
ufbt          # build into dist/
ufbt launch   # build, install and start

# tests on a PC
gcc -std=c11 -Wall -Wextra -Werror -O1 -o /tmp/test_protocol \
    netatmo_protocol.c tests/test_protocol.c -lm && /tmp/test_protocol
gcc -std=gnu11 -Wall -Wextra -Werror -O1 -o /tmp/test_history \
    netatmo_history.c netatmo_protocol.c tests/test_history.c -lm && /tmp/test_history
```

`log info` on the USB command line shows received frames as hex.

| File | Content |
| --- | --- |
| `netatmo_weather.c`, `app.h` | start, end and shared state of the app |
| `app_*.c` | screens, screensaver, history, Config, calibration, device list, storage, receiver |
| `netatmo_protocol.*` | decoder, CO2 formula, CSV format (also runs on a PC) |
| `netatmo_history.*` | statistics and trends from the CSV files (also runs on a PC) |
| `tests/` | PC tests and a USB frame recorder |

## Credits and license

Based on the [Bresser Weather app](https://github.com/vindolin/flipperzero-bresser-weather)
by Thomas Schüßler (vindolin), version 1.0 from its
[earlier repository](https://github.com/vindolin/Flipper-Bresser-App-sha256-archive).
The payload format comes from `netatmo_thw.c` by Klaus Peter Renner in
[rtl_433](https://github.com/merbanan/rtl_433); this is an independent implementation.

MIT, see [LICENSE](LICENSE). Netatmo is a trademark of its owner; this project is not
affiliated with it.
