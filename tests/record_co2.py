"""Log every full-length Netatmo frame the Flipper receives, with wall-clock time.

Usage: python3 record_co2.py OUTPUT_FILE [HOURS]   (needs pyserial)
"""
import glob
import re
import sys
import time

import serial

hours = float(sys.argv[2]) if len(sys.argv) > 2 else 12
end = time.time() + hours * 3600
with open(sys.argv[1], "a") as out:
    while time.time() < end:
        try:
            port = serial.Serial(glob.glob("/dev/cu.usbmodemflip*")[0], 230400, timeout=0.5)
            port.write(b"\x03\r")
            time.sleep(0.5)
            port.read(9999)
            port.write(b"log info\r")
            buf = ""
            heard = time.time()
            # The base is heard every 6.4 s, so a silent minute means a dead link.
            while time.time() < min(end, heard + 60):
                buf += port.read(4096).decode("utf8", "replace")
                *lines, buf = buf.split("\n")
                for line in lines:
                    match = re.search(r"raw ([0-9A-F]+)", line)
                    if match:
                        heard = time.time()
                    if match and match[1][:2] not in ("06", "08", "0A"):
                        print(time.strftime("%Y-%m-%d %H:%M:%S"), match[1], file=out, flush=True)
            port.close()
        except (IndexError, OSError):  # unplugged: wait for it to come back
            time.sleep(5)
