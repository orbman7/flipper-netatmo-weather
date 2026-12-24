# Netatmo Weather

Netatmo Weather is an unofficial, passive 868.95 MHz receiver for the radio modules of the Netatmo Weather Station.

- Outdoor module: temperature, humidity, battery voltage.
- Additional indoor modules: temperature, humidity, battery voltage and, after a simple calibration, estimated CO2.
- Wind gauge: wind speed, direction, battery voltage.
- Base station: its ID and the modules it polls.
- Other modules are listed with their raw data.
- Full readings are saved to the SD card as CSV, one file per day.
- Use Up and Down to select a device and Right to cycle list readings, Left to go back.
- Press Left on the first list reading for the Config screen: °C or °F, the EU or US frequency (916.0 MHz, experimental and untested), CO2 calibration, the CO2 level to highlight and beep at (1600 ppm by default), and when to delete old data (never by default).
- Press OK for details, or Back to return. In the list, Back asks before closing the app.
- On the detail page, press Right for a graph of the last 1, 3, 6, 12 or 24 hours.
- The history report in Config shows the first and last record and the lowest, average and highest values of each module, and its strongest signal.
- Hold OK on the list to clear it, or on the detail page to forget one device.

The base station's own readings (CO2, noise, pressure) are sent over Wi-Fi and cannot be received. No additional hardware is required.
