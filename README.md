# Netatmo Weather for Flipper Zero

An unofficial app that listens to the 868.95 MHz link between a **Netatmo
Weather Station** and its modules, using the Flipper's internal CC1101.
Nothing is transmitted.

Based on the [Bresser Weather app](https://github.com/vindolin/flipperzero-bresser-weather)
by Thomas Schüßler (vindolin), version 1.0 from its
[earlier repository](https://github.com/vindolin/Flipper-Bresser-App-sha256-archive).
The radio setup, the decoder and most of the
screens were changed or rewritten for Netatmo; it no longer receives Bresser
sensors.

![App icon](icon.png)

> **Status:** tested on a Flipper Zero (Momentum, API 87.1) with one real
> station with three modules, at 100.8 kbit/s. The wind gauge has only been
> tested on a PC against a published frame.

## What it can show

| Device | Shown |
| --- | --- |
| Outdoor module (NAModule1) | temperature, humidity, battery, firmware |
| Additional indoor module (NAModule4) | temperature, humidity, battery, firmware, CO2 (needs calibration) |
| Wind gauge (NAModule2) | wind speed, direction, highest value received, battery, firmware |
| Base station (NAMain) | its ID and which modules it polls |
| Other frames with a valid CRC, e.g. rain gauge | raw bytes only: no public description of their payload was found |

The base station's own readings (indoor temperature, CO2, noise, pressure) go
out over Wi-Fi and are not on this radio link.

## Usage

Build and install with `ufbt launch` (see [Build and test](#build-and-test)), or
copy a built `dist/netatmo_weather.fap` to `apps/Sub-GHz/` on the SD card. Start
it from *Apps -> Sub-GHz -> Netatmo Weather*.

Modules send a short status about every 6 s and the temperature modules send a
full reading less often (50 s to a few minutes between received ones). A new
module shows `waiting` until then. Allow a few minutes, since the app may first
have to find the right bit rate.

| Control | Action |
| --- | --- |
| Up/Down | Select a device |
| Right (list) | Cycle reading, CO2, battery + RSSI, radio link to the base (`lnk`) |
| Left (list) | Back to the previous reading; from the first one (temperature and humidity), open the [Config](#config) screen |
| OK / Back | Open details / go back; in the list, asks before closing the app |
| Right / Left (details) | Open the [trends](#trends) of this device / go back |
| OK (trends) | Switch between the last 1, 3, 6, 12 and 24 hours |
| Hold OK (list / details) | Clear all / forget the selected device |

The top bar shows `base + 3` while the base station is heard as well as three
modules, `2 bases + 6` with a neighbour's station in range, and `3 modules` if no
base has been heard for a minute. Up to 24 devices are listed; then a new
one replaces the device not heard for longest. The list is
grouped by station: the base first, then its modules by ID. Devices with the same
sync word (on the detail page) are taken to be one station.

Four devices fit on the screen. Small arrows at the bottom right show that there
are more above or below; scroll with Up/Down. A device is
listed at once after a full reading, otherwise (base, `M`, `?`) when its ID has
been received twice, because noise sometimes passes the checksum by chance. The
CSV file keeps single undocumented frames.

Frames with an impossible value are ignored completely, also in the CSV file:
battery below 2.5 V or above 8 V, temperature outside -60 to 90 °C, humidity
above 100 %, wind of 400 km/h or more, or a link level above 0 dB.

A tiny circle after the ID means that a frame from this device has just arrived.
A long frame, such as a full reading, shows a radio symbol instead (unless a long
wind value such as `100km/h NNE` leaves no room for it).

List prefix: `O` outdoor, `I` indoor, `W` wind, `B` base, `M` module without a
full reading yet, `?` undocumented frame. `!` means the shown reading is over 10
minutes old, even if the module still checks in. The detail page shows the age of
the last full reading at the top and that of the CO2 value next to it. Its last
line starts with the station's sync word.

### Config

Change a setting with Left/Right; Back returns to the list. Settings are saved at
once in `/ext/apps_data/netatmo_weather/config.txt` and read when the app starts.

- *Temperature*: °C (default) or °F on the screen. The CSV files always use °C.
- *Frequency*: `EU 868` (default, 868.95 MHz) or `US 916` (916.0 MHz).
- *CO2 calib.*: see [CO2 calibration](#co2-calibration).
- *CO2 alert ppm*: 800 to 3000 ppm, default 1600. The app shows a CO2 value in
  inverse colours when it reaches this level, in the list (press Right for CO2)
  and on the detail page. Only calibrated modules have a ppm value.
- *CO2 beep*: `On` (default) or `Off`. A short beep for each received CO2 value
  at or above the alert level, which is every few minutes per module. It follows
  the Flipper's volume setting. The app must be open.
- *History report*: press OK, see [History report](#history-report).
- *Delete after*: `Never` (default), 7, 30, 90 or 180 days. Press OK on a value
  marked with `?` to set it. The app shows how many CSV files and CO2
  calibrations are older, and *Delete* removes them for good, now and each time
  the app starts. Files with other names are kept.
  At the start, an old calibration is repeated instead of deleted if the room was
  aired (see *Automatic recalibration*). Ages come from the Flipper's clock, so
  make sure that it is right.

**`US 916` is experimental and has never received a real US station.** The
frequency comes from US filings: the
[weather station's grant](https://fccid.io/N3A-NWS02IN) covers 916.0-916.9 MHz,
and the [newer outdoor module's report](https://fcc.report/FCC-ID/N3A-NWS03OUT)
names 916.0 MHz for operation and 916.8 MHz for pairing. Bit rate, deviation and
frame format are assumed to be the same as in Europe. The wind and rain gauges
are approved for 916-922 MHz, so they may use other channels. Reports from US
owners are welcome.

### Saved readings

Every full reading is added to a CSV file on the SD card, one file per day:
`/ext/apps_data/netatmo_weather/2026-12-23.csv`. The times come from the
Flipper's clock. Columns: time, ID, type, temperature, humidity, CO2 (ppm and
raw), wind speed and direction, battery, link, RSSI, and the raw bytes of
undocumented frames. A field is empty when that frame did not contain the value;
CO2 comes only every few minutes. The app must be open to record. The bottom of
the list shows how many readings were saved. If the file cannot be written, for
example while it is copied over USB, it shows how many are *not saved*: the last
32 of them are kept and saved as soon as possible, but not after the app is closed.

### Trends

Right on the detail page shows how the values of the device changed in the last
hour: temperature, CO2 and humidity, or wind speed, whatever it sends. The
large number is the latest value, the small ones above it are the lowest and the
highest. OK switches to 3, 6, 12 and 24 hours, Up/Down to another device. The
graph is built from the CSV files and moves on by itself.
A dotted line joins the values before and after a time without any, usually
because the app was closed. Small changes are drawn flat: the full height is at
least 1 °C, 100 ppm, 4 % or 5 km/h. There is no trend for rain, since the format
of the rain gauge is unknown.

### History report

*History report* in Config reads all CSV files on the SD card and shows one page
for each module: the first and last record, their number, and the lowest, average
and highest value. Up/Down changes the module. Right shows the strongest signal
the Flipper received from it, which hints at how close the module is: -50 dBm is
near, -100 dBm far away or behind walls. It also depends on where the Flipper was.
For indoor modules the CO2 calibration follows: its date, the reference point,
from when it is repeated automatically, and the last failed try.

About 1 MB is read in 9 seconds, or one to two seconds for a full day with three
modules. New readings are still received and saved meanwhile, and Back cancels.
Both screens work out CO2 with the current calibration, also for older records;
without one, they use the ppm values saved in the file. Devices with a single
record without values are left out, since they are mostly noise.

### CO2 calibration

Until a module is calibrated, only its raw CO2 number is shown. Air the room
well once while the app is open and saving readings. At any time in the next
days, open Config, choose the module (the last six digits of its ID) under
*CO2 calib.* with Left/Right and press OK. The app finds the lowest CO2 level in
the CSV files of the last 7 days that two readings in a row reached, so that a
single odd value does no harm: air the room for at least 15 minutes. *Set* takes
it as fresh air (420 ppm). The date is saved and shown there the next time.
Repeat it now and then, since the sensors drift.

Only a room with a reasonably low level can be calibrated. If the current
calibration puts the lowest level above 600 ppm, the app refuses: air the room
first. A new module has no ppm value to judge by, so the app asks whether the
room was aired; if it was not, all values will read much too low. If an old
calibration is so far off that it blocks a new one, delete it first: press OK
(*Delete*) in the same dialog and confirm with Right. A module can be chosen once
a full reading of it has arrived, or at any time if it is calibrated.

**Automatic recalibration.** When CO2 arrives from a module whose calibration is
more than 7 days old, the app repeats it by itself with the lowest level of the
last 7 complete days, under the same 600 ppm condition. If the room was not aired,
it keeps the old calibration, adds the date of the failed try to the module's line
in `co2.txt`, and later searches only the days since then, once a day.

For better accuracy, edit `/ext/apps_data/netatmo_weather/co2.txt` with a value
from the Netatmo app. One line per module: ID, raw number, ppm at that moment and
the date, for example `01123403 155716 736 2026-12-24`. A second date is that of a
failed automatic try; leave it out. Close the app before editing. A line without
a date, as in older versions, gets the current one at the next start.

## Protocol

```
AA AA .. | sync (2) | LEN (1) | payload (LEN bytes) | CRC (2)
```

2-FSK, about ±50 kHz deviation, 868.95 MHz (Europe). CRC-16 with polynomial
`0x8005` and init `0xFFFF`, over LEN and payload, high byte first. No
encryption. Offsets below count from the LEN byte.

| Frame | LEN | Content |
| --- | --- | --- |
| all | | 1-4 ID, 5 status, 6 link signal (signed dB, `0x88` = none), see below |
| module status | `06` | nothing else |
| outdoor, indoor | `19` | 7-8 battery (LE, 2 mV outdoor, 1 mV indoor), 17 firmware, 22-23 temperature (LE, signed, 0.1 °C), 25 humidity % |
| indoor with CO2 | `1E` | as above, plus 27-30 probably the raw CO2 sensor signal (LE), see below |
| wind | `31` | 7-8 battery (LE, 1 mV), 17 firmware, 25-28 two 315° components, 29-32 two 45° components (LE, signed, 0.1 km/h) |
| base request | `08` | 1-4 base ID, then pairs of module number and a value, see below |

### Uncertain points

* **Sync word.** rtl_433 expects `E712`. A user reported a module it does not
  decode ([issue 3649](https://github.com/merbanan/rtl_433/issues/3649)).
  Shifting the posted bits by one shows the same frame format behind sync
  `8E4B`, with a correct CRC in two of the three short frames. Whether the sync
  depends on the station or the hardware generation is unknown. The station
  used for testing has a third one, `E9C8`, which suggests it varies per
  station. The app accepts any sync word and relies on the CRC.
* **Indoor or outdoor.** Both send the same frame. The app tells them apart by
  the raw battery value (below 3500 is outdoor), because the units differ.
  This matches the test station's owner's labels, but is an inference.
* **CO2 is sent raw, not in ppm.** Indoor modules send it in a longer frame
  (`1E`) about every 5 minutes: tag `0E`, then a 4-byte number (LE) that falls as
  CO2 rises, probably the light level of an infrared sensor. The app uses
  `ppm = (known_ppm + 2000) * exp(-0.0000451 * (raw - known_raw)) - 2000`. One
  curve fits both test modules, but their levels differ a lot, so each module
  needs its own known point. It was fitted to 41 readings from one day against
  Netatmo's export (500 to 1560 ppm, taken 3 minutes later, as Netatmo's values
  lag behind). The error was 23 ppm on average (RMS) and 79 at worst; for
  readings left out of the fit, 25 on average. Ten later readings, from 1580 to
  1890 ppm, were off by 44 on average and 73 at worst. With only the lowest
  reading of each module as the known point, the error over all readings was 38
  on average and 91 at worst. Above 1900 ppm it is untested. An earlier,
  steeper formula, fitted below 1040 ppm, read up to 500 ppm too high at higher
  levels. A rare frame (`29`) adds tag `11`
  with values that stay constant per module, possibly Netatmo's calibration.
* **Bit rate and frequency.** Sources give 97.6, 100 and 117.6 kbit/s at
  868.95 MHz. The test station works best at 100.8 kbit/s and 868.99 MHz. The
  app starts there, tries the published values every 15 s until it hears
  something, and settles once full readings arrive.
* **Signal levels.** rtl_433 describes byte 6 as the signal strength "from base"
  and the values in the base request as those of the modules. On the test
  station byte 6 varied and differed per module, so it is probably how well the
  module hears the base. The value in the request was `AA` in all but one frame,
  which had `88` for one module, so its meaning is unclear; the app shows it as
  plain hex on the base station's page.
* **Base with one module.** It would send a request as long as a status frame.
  The app tells them apart by the first ID byte (`00` base, `01` module), which
  is inferred from the few published IDs.
* **US models** use 916.0 MHz according to US filings. Support for them is
  experimental and untested, see [Config](#config).

## Receiver design

As the sync word is unknown, the CC1101 runs with sync detection off and
infinite packet length, which delivers a continuous bit stream. A thread drains
the 64-byte FIFO every 1-3 ms and `netatmo_stream_feed()` looks for frames at
every bit position (about 7% CPU). Learned on hardware:

* Syncing on the `AAAA` preamble also yields a stream, but only after a match,
  and the RSSI register then stays frozen.
* Do not log or wait in the receiver thread: the FIFO overflows after 5 ms.
* Keep the automatic frequency correction off and tune properly instead. Long
  runs of zero bytes drag it off the carrier, which damaged most long frames.
* If a bit is still lost in such a run, the decoder puts one zero back and
  checks the CRC again.
* Never flush while receiving: `SFRX` outside IDLE leaves the CC1101 deaf.

## Build and test

Uses [ufbt](https://github.com/flipperdevices/flipperzero-ufbt)
(`python3 -m pip install --user ufbt`). Build with the SDK that matches your
firmware's API version. Builds against the official SDK 1.5.1 (API 88.2) and the
Momentum SDK (API 87.1); only the latter was run on a device.

```bash
ufbt          # build into dist/
ufbt launch   # build, install and start

# decoder tests on a PC
gcc -std=c11 -Wall -Wextra -Werror -O1 -o /tmp/test_protocol \
    netatmo_protocol.c tests/test_protocol.c -lm && /tmp/test_protocol
gcc -std=gnu11 -Wall -Wextra -Werror -O1 -o /tmp/test_history \
    netatmo_history.c netatmo_protocol.c tests/test_history.c -lm && /tmp/test_history
```

Received frames are written to the log (`log info` on the USB command line) as
hex. `tests/record_co2.py` records them on a PC over USB.

```text
application.fam       Flipper app manifest
netatmo_weather.c     start and end of the app, events
app.h                 state of the app, functions shared by its parts
app_screens.c         device list and detail page
app_history.c         trends and history report
app_config.c          Config screen, deleting old data
app_calibration.c     CO2 calibration
app_sensors.c         list of received devices
app_storage.c         settings, calibration and CSV files
app_radio.c           receiver
netatmo_protocol.c/.h decoder, CO2 formula, CSV format (no Flipper dependencies)
netatmo_history.c/.h  reads the CSV files back: statistics and trends (same)
tests/                PC tests and the USB recorder
docs/, manifest.yml   App Catalog texts and manifest
```

## Credits

* Payload format: [rtl_433](https://github.com/merbanan/rtl_433)
  `netatmo_thw.c` by Klaus Peter Renner. This is an independent implementation.
* Original [Bresser Weather app](https://github.com/vindolin/flipperzero-bresser-weather)
  by Thomas Schüßler, MIT license.

## License

MIT, see [LICENSE](LICENSE). The copyright notice of the original app is kept.

Netatmo is a trademark of its owner; this project is not affiliated with it.
