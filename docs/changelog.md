v1.0:

- Initial Netatmo release, based on the Bresser Weather app.
- Receives the Netatmo outdoor module, additional indoor modules, wind gauge and base station requests on 868.95 MHz.
- Shows estimated CO2 for indoor modules after a one-button fresh air calibration.
- Saves full readings to the SD card as CSV, one file per day.
- Groups devices by station and supports several stations in range.
- Lists a device with undocumented frames only after two frames, and shows arrows when the list is longer than the screen.
- Corrected CO2 formula: the first one read much too high above about 950 ppm. Calibration needs only one known point per module.
- When the list is full, a new device replaces the one not heard for longest (idea from Bresser Weather).
