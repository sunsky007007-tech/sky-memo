"""Small serial session helper for driving the device console in tests."""
import re
import time

import serial

PORT = "/dev/cu.usbmodem21401"


class Console:
    def __init__(self, port=PORT):
        self.ser = serial.Serial(port, 115200, timeout=0.2)
        self.buf = ""
        time.sleep(0.3)
        self.ser.reset_input_buffer()

    def _read(self):
        data = self.ser.read(8192)
        if data:
            self.buf += data.decode("utf-8", "replace").replace("\r", "")
        return bool(data)

    def send(self, line):
        self.ser.write((line + "\n").encode("utf-8"))
        self.ser.flush()

    def wait_for(self, pattern, timeout=60.0):
        """Reads until `pattern` (regex) appears; returns (matched_text, text_before)."""
        end = time.time() + timeout
        start_len = len(self.buf)
        while time.time() < end:
            self._read()
            m = re.search(pattern, self.buf[start_len:], re.M)
            if m:
                text = self.buf[start_len:start_len + m.end()]
                self.buf = self.buf[start_len + m.end():]
                return True, text
        return False, self.buf[start_len:]

    def cmd(self, line, pattern, timeout=60.0):
        self.buf = self.buf[-2000:]
        self.send(line)
        ok, text = self.wait_for(pattern, timeout)
        return ok, text

    def drain(self, secs):
        end = time.time() + secs
        while time.time() < end:
            self._read()
        out, self.buf = self.buf, ""
        return out

    def close(self):
        self.ser.close()
