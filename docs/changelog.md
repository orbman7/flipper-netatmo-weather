v1.0:

- Initial Netatmo release, based on the Bresser Weather app.
- Receives the Netatmo outdoor module, additional indoor modules, wind gauge and base station requests on 868.95 MHz.
- Shows estimated CO2 for indoor modules after a one-button fresh air calibration.
- Saves full readings to the SD card as CSV, one file per day.
- Groups devices by station and supports several stations in range.
- Lists a device without a full reading only after two frames, and shows arrows when the list is longer than the screen.
- Corrected CO2 formula: the first one read much too high above about 950 ppm. Calibration needs only one known point per module.
- When the list is full, a new device replaces the one not heard for longest (idea from Bresser Weather).
- Ignores frames with impossible values, such as a battery at 49 V: they are noise.
- Shows a tiny circle next to a device ID for 1.5 seconds after each frame from it, or a radio symbol for 2 seconds after a long frame.
- Adds a Config screen (Left in the list) to show temperatures in °F. The setting is saved.
- Adds an experimental setting for the US frequency, 916.0 MHz. It has not been tested with a US station.
- CO2 calibration moved to the Config screen. It now uses the lowest level in the CSV files of the last 7 days instead of the current one, refuses if that is not close to fresh air, and shows the date of the last calibration.
- Repeats a CO2 calibration automatically once it is more than 7 days old, if the room was aired since.
- Adds a setting to delete CSV files and CO2 calibrations older than 7, 30, 90 or 180 days, after a confirmation and at each start. Off by default.
- A CO2 calibration can be deleted in Config.
- CO2 calibrations without a date, from older versions, get the current date at the start.
- Highlights CO2 values from 1600 ppm on and beeps when one is received. The level and the beep can be changed in Config.
