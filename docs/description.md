# Netatmo Weather

An unofficial receiver for the radio modules of the Netatmo Weather Station (868.95 MHz). It never transmits and needs no extra hardware.

- Outdoor module: temperature, humidity, battery.
- Additional indoor modules: the same and, after a calibration, estimated CO2.
- Wind gauge: wind speed, direction, battery.
- Locate module: helps to find a module by its signal.
- Screensaver with the temperature or CO2 level in large digits.
- Saves readings to the SD card as CSV and shows trends and a history report.

Controls:

- Up/Down: select a device. Right/Left: next or previous screen.
- Left on the first screen: Config, with °C or °F, frequency (US is experimental), CO2 calibration and alert, history report, and deleting old data.
- OK: details. Right on the details: trends, where OK changes the time.
- Hold OK: clear the list, or remove or block the device on the details.

The base station's own readings are sent over Wi-Fi and cannot be received.
