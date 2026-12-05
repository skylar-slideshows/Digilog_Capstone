import datetime
import sys
import time
import re
import threading
import base64
import zlib
from typing import Callable, Optional, List
import serial
import serial.tools.list_ports

from config import debug_no_serial_timeout, console_usb_vid, console_usb_pid, console_usb_product

# Matches an ack reply from the STM32: "$ack <original command text>^"
_ACK_PATTERN = re.compile(r"\$ack (.*?)\^")
# Replies to the bucket-firmware upload: "$fw ok 0^", "$fw ack <next>^", "$fw done ...^", "$fw err <why>^"
_FW_PATTERN = re.compile(r"\$fw (.*?)\^")
# What a bucket firmware image looks like (the buckets' fw_update.h)
BUCKET_FW_MAGIC = b"DGLG-BKT-FW-INFO"
BUCKET_FW_MAX = 254 * 1024      # a flash bank less its last page
BUCKET_FW_CHUNK = 512           # bytes per "fw d" command (base64: about 700 characters)

# Everything the console sends is framed "$<command>^", with no newline. A '$' inside an
# unfinished frame starts a new one, so a frame cut short by a lost byte can't swallow the next.
_FRAME_PATTERN = re.compile(r"\$([^$^]*)\^")
_MAX_PARTIAL_FRAME = 4096

# The reader waits this long for data before checking whether it should stop. Short, so
# disconnect() (which waits 0.5s for the reader) never has to abandon it.
_READ_TIMEOUT_S = 0.1
# A write that the console hasn't taken within this time fails instead of hanging the caller.
# The master controller slows the computer down while it's busy (USB flow control), but only
# for milliseconds.
_WRITE_TIMEOUT_S = 2.0

_DEBUG_SENT_COLOR = (80, 220, 120, 255)
_DEBUG_NO_ACK_COLOR = (220, 80, 80, 255)


class STM32Serial:
    """
    Serial communication with the console: the master controller's USB serial port, or a bucket
    controller's USART. Provides connection management, asynchronous background reading, and
    byte/string transmission.
    """

    def __init__(self, port: str = "", baudrate: int = 921600, timeout: float = _READ_TIMEOUT_S):
        self.port = port
        self.baudrate = baudrate
        self.timeout = timeout
        self._ser: Optional[serial.Serial] = None
        self._rx_thread: Optional[threading.Thread] = None
        self._running = False
        self._lock = threading.Lock()

        # Ack tracking: incoming "$ack <message>^" replies are scanned out of the raw
        # receive stream independently of on_receive, so callers can wait for a specific ack.
        self._ack_rx_buffer = ""
        self._ack_lock = threading.Lock()
        self._ack_event = threading.Event()
        self._last_ack_message: Optional[str] = None
        # "$fw ...^" replies (the bucket-firmware upload), scanned out the same way
        self._fw_rx_buffer = ""
        self._fw_lock = threading.Lock()
        self._fw_event = threading.Event()
        self._fw_replies: List[str] = []

        # Callbacks for asynchronous serial events
        self.on_receive: Optional[Callable[[bytes], None]] = None
        self.on_error: Optional[Callable[[str], None]] = None
        self.on_status_change: Optional[Callable[[str], None]] = None
        # Called (from the reader thread) when the port stops working, e.g. the console was unplugged
        self.on_disconnect: Optional[Callable[[str], None]] = None
        # Debug-only console logging (see debug_no_serial_timeout): (text, color) -> None
        self.on_debug_log: Optional[Callable[[str, tuple], None]] = None

    @staticmethod
    def available_ports() -> List[str]:
        """List all available serial COM / tty ports on the system."""
        return [p.device for p in serial.tools.list_ports.comports()]

    @staticmethod
    def find_console_port() -> Optional[str]:
        """The Digilog master controller's USB serial port, or None if it isn't plugged in.
        Recognised by its USB vendor/product IDs, or failing that its product name (both set in
        CONFIG.yaml). On macOS this gives the /dev/cu.usbmodem... name."""
        ports = list(serial.tools.list_ports.comports())
        for p in ports:
            if p.vid == console_usb_vid and p.pid == console_usb_pid:
                return p.device
        if console_usb_product:
            wanted = console_usb_product.lower()
            for p in ports:
                if wanted in (p.product or "").lower() or wanted in (p.description or "").lower():
                    return p.device
        return None

    @staticmethod
    def extract_frames(text: str) -> tuple[list[str], str]:
        """Splits received text into complete "$<command>^" frames (returned without the $ and ^)
        and whatever is left after the last one, to be kept until the rest arrives."""
        frames = _FRAME_PATTERN.findall(text)
        last_close = text.rfind("^")
        rest = text[last_close + 1:] if last_close >= 0 else text
        return frames, rest[-_MAX_PARTIAL_FRAME:]

    @property
    def is_connected(self) -> bool:
        """Return True if the serial port is currently open."""
        return self._ser is not None and self._ser.is_open

    def connect(self, port: str, baudrate: int = 921600) -> tuple[bool, str]:
        """
        Connect to the STM32 USART serial port.
        Returns a tuple of (success: bool, status_message: str).
        """
        self.port = port
        self.baudrate = baudrate
        self.disconnect()

        try:
            # The baud rate only matters on a real UART; over USB it is ignored. Opening the port
            # raises DTR, which tells the master controller a new session has started.
            self._ser = serial.Serial(
                port=self.port,
                baudrate=self.baudrate,
                timeout=self.timeout,
                write_timeout=_WRITE_TIMEOUT_S,
            )
            self._ser.reset_input_buffer()
            self._running = True
            self._rx_thread = threading.Thread(target=self._listen_loop, daemon=True)
            self._rx_thread.start()
            msg = f"Connected to {self.port} @ {self.baudrate}"
            if self.on_status_change:
                self.on_status_change(msg)
            return True, msg
        except Exception as e:
            msg = f"Error connecting to {self.port}: {e}"
            if self.on_error:
                self.on_error(msg)
            return False, msg

    def disconnect(self):
        """Disconnect the serial port and terminate the listener thread."""
        self._running = False
        if self._rx_thread and self._rx_thread.is_alive() and self._rx_thread is not threading.current_thread():
            self._rx_thread.join(timeout=0.5)
        self._rx_thread = None

        with self._lock:
            if self._ser and self._ser.is_open:
                try:
                    self._ser.close()
                except Exception:
                    pass
            self._ser = None

    def send(self, data: bytes | str, wrap: bool = True) -> tuple[bool, str, int]:
        """
        Send raw bytes or string payload to STM32 over USART.
        String payloads are wrapped as "%<data>%" so the STM32 can frame each command, unless wrap=False.
        Returns a tuple of (success: bool, status_message: str, bytes_written: int).
        """
        if not self.is_connected or not self._ser:
            msg = "Error - Port not open"
            if self.on_error:
                self.on_error(msg)
            return False, msg, 0

        if isinstance(data, str):
            wrapped = f"%{data}%" if wrap else data
            payload = wrapped.encode('utf-8')
        else:
            wrapped = None
            payload = data

        lost = None
        with self._lock:
            ser = self._ser
            if ser is None:
                msg = "Error - Port not open"
                if self.on_error:
                    self.on_error(msg)
                return False, msg, 0
            try:
                written = ser.write(payload)
                ser.flush()
                msg = f"Sent {written} bytes"
                if debug_no_serial_timeout and wrapped is not None and self.on_debug_log:
                    self.on_debug_log(f"> {wrapped}\n", _DEBUG_SENT_COLOR)
                return True, msg, written
            except serial.SerialTimeoutException:
                msg = "Error sending data: the console didn't accept it in time"
            except Exception as e:
                msg = f"Error sending data: {e}"
                lost = e  # the port itself failed, e.g. the console was unplugged
        if self.on_error:
            self.on_error(msg)
        if lost is not None:
            self._lost_connection(lost)
        return False, msg, 0

    def send_knob_update(self, channel: int, ctrl_id: int, value: int, wait_ack: bool = False,
                          timeout: float = 0.1, max_retries: int = 5) -> tuple[bool, str, int]:
        """Send a knob update using the STM32 protocol: ud <channel> <ctrl_id> <uint16>."""
        if not 0 <= channel:
            return False, "Error - Invalid channel", 0
        if not 0 <= ctrl_id:
            return False, "Error - Invalid ctrl_id", 0
        if not 0 <= value <= 0xFFFF:
            return False, "Error - Knob value must be an unsigned 16-bit integer", 0
        data = f"ud {channel} {ctrl_id} {value}"
        if wait_ack:
            return self.send_with_ack(data, timeout=timeout, max_retries=max_retries)
        return self.send(data)

    def send_switch_update(self, channel: int, sw_id: int, value: bool | int | str, wait_ack: bool = False,
                           timeout: float = 0.1, max_retries: int = 5) -> tuple[bool, str, int]:
        """Send a switch update using the STM32 protocol: sw <channel> <sw_id> <value>."""
        if channel < 0 or sw_id < 0:
            return False, "Error - Invalid channel or sw_id", 0
        if isinstance(value, bool):
            value = int(value)
        elif isinstance(value, int) and value in (0, 1):
            value = str(value)
        elif isinstance(value, str) and value in ("00", "01", "10"):
            pass
        else:
            return False, "Error - Switch value must be 0, 1, 00, 01, or 10", 0
        data = f"sw {channel} {sw_id} {value}"
        if wait_ack:
            return self.send_with_ack(data, timeout=timeout, max_retries=max_retries)
        return self.send(data)

    def send_channel_select(self, channel: int | list[int], suffix: str = "", wait_ack: bool = False,
                            timeout: float = 0.1, max_retries: int = 5) -> tuple[bool, str, int]:
        """Send a channel select command: 'sel <channel>' for a single channel, or
        'sel <a>:<b>:<c>' (in selection order) for a multi/range-select. suffix, if given
        (e.g. "link"/"unlink"), is appended as a word before the closing frame."""
        if isinstance(channel, (list, tuple)):
            if not channel or any(c < 0 for c in channel):
                return False, "Error - Invalid channel", 0
            payload = ":".join(str(c) for c in channel)
        else:
            if channel < 0:
                return False, "Error - Invalid channel", 0
            payload = str(channel)
        if suffix:
            payload += f" {suffix}"
        data = f"sel {payload}"
        if wait_ack:
            return self.send_with_ack(data, timeout=timeout, max_retries=max_retries)
        return self.send(data)

    def send_channel_name(self, channel: int, name: str, wait_ack: bool = False,
                          timeout: float = 0.1, max_retries: int = 5) -> tuple[bool, str, int]:
        """Send a channel name update using the STM32 protocol: chnm <channel> <name>."""
        if channel < 0:
            return False, "Error - Invalid channel", 0
        data = f"chnm {channel} {name}"
        if wait_ack:
            return self.send_with_ack(data, timeout=timeout, max_retries=max_retries)
        return self.send(data)

    def send_time(self, when: Optional[datetime.datetime] = None, wait_ack: bool = True,
                  timeout: float = 0.2, max_retries: int = 5) -> tuple[bool, str, int]:
        """Set the console's clock (it names mixes and dates their files): this computer's local time,
        as "time YYYY-MM-DD HH:MM:SS"."""
        data = (when or datetime.datetime.now()).strftime("time %Y-%m-%d %H:%M:%S")
        if wait_ack:
            return self.send_with_ack(data, timeout=timeout, max_retries=max_retries)
        return self.send(data)

    def send_with_ack(self, data: str, timeout: float = 0.1, max_retries: int = 5) -> tuple[bool, str, int]:
        """
        Send a string command and wait for a matching "$ack <data>^" reply from the STM32,
        resending on timeout up to max_retries times. Returns as soon as the matching ack
        arrives (no fixed delay). If no matching ack arrives after max_retries attempts,
        returns a failure result and sends nothing further - unless debug_no_serial_timeout
        is set, in which case the ack check still runs (200ms/5 retries, logging "no ack" in
        red) but a missing ack is treated as non-fatal so the caller can keep going.
        """
        debug = debug_no_serial_timeout
        if debug:
            timeout, max_retries = 0.2, 5
        expected = data.strip()
        last_msg = "Error - Port not open"
        last_written = 0
        for _ in range(max_retries):
            with self._ack_lock:
                self._ack_event.clear()
                self._last_ack_message = None
            success, last_msg, last_written = self.send(data)
            if not success:
                return False, last_msg, last_written
            deadline = time.monotonic() + timeout
            acked = False
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not self._ack_event.wait(remaining):
                    break
                with self._ack_lock:
                    received = self._last_ack_message
                    self._ack_event.clear()
                if received == expected:
                    acked = True
                    break
                # Stale/mismatched ack - keep waiting until this attempt's deadline.
            if acked:
                return True, "Ack received", last_written
            if debug and self.on_debug_log:
                self.on_debug_log(f"No ack: {data}\n", _DEBUG_NO_ACK_COLOR)
        if debug:
            return True, "Debug - no ack, continuing", last_written
        msg = f"Error - No ack after {max_retries} attempts"
        if self.on_error:
            self.on_error(msg)
        return False, msg, last_written

    def _process_ack_data(self, text: str):
        """Scan newly received text for "$ack <message>^" replies, independent of on_receive."""
        with self._ack_lock:
            self._ack_rx_buffer += text
            last_end = 0
            for match in _ACK_PATTERN.finditer(self._ack_rx_buffer):
                self._last_ack_message = match.group(1).strip()
                last_end = match.end()
                self._ack_event.set()
            if last_end:
                self._ack_rx_buffer = self._ack_rx_buffer[last_end:]
            elif len(self._ack_rx_buffer) > 2048:
                self._ack_rx_buffer = self._ack_rx_buffer[-2048:]

    def _process_fw_data(self, text: str):
        """Scan newly received text for "$fw ...^" replies (the bucket-firmware upload)."""
        with self._fw_lock:
            self._fw_rx_buffer += text
            last_end = 0
            for match in _FW_PATTERN.finditer(self._fw_rx_buffer):
                self._fw_replies.append(match.group(1).strip())
                last_end = match.end()
                self._fw_event.set()
            if last_end:
                self._fw_rx_buffer = self._fw_rx_buffer[last_end:]
            elif len(self._fw_rx_buffer) > 4096:
                self._fw_rx_buffer = self._fw_rx_buffer[-4096:]

    def _fw_request(self, command: str, accept, timeout: float, tries: int = 3):
        """Send a "fw ..." command and wait for a reply that accept() takes (a reply starting "err"
        always ends it). Returns the reply, or None if none came after every try."""
        for _ in range(tries):
            with self._fw_lock:
                self._fw_replies.clear()
                self._fw_event.clear()
            ok, msg, _ = self.send(command)
            if not ok:
                return "err " + msg
            deadline = time.monotonic() + timeout
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not self._fw_event.wait(remaining):
                    break
                with self._fw_lock:
                    replies, self._fw_replies = self._fw_replies, []
                    self._fw_event.clear()
                for reply in replies:
                    if reply.startswith("err") or accept(reply):
                        return reply
        return None

    @staticmethod
    def bucket_firmware_info(data: bytes):
        """What a bucket image says about itself: (version, date, time), or an error text."""
        if len(data) < 1024 or len(data) > BUCKET_FW_MAX:
            return None, f"{len(data)} bytes: a bucket image is 1 KB to {BUCKET_FW_MAX // 1024} KB (a Debug build may be too big; Release fits)"
        at = data.find(BUCKET_FW_MAGIC)
        while at >= 0 and at % 4:
            at = data.find(BUCKET_FW_MAGIC, at + 1)
        if at < 0 or at + 52 > len(data):
            return None, "not a bucket firmware image (no bucket marker: is it the master's?)"
        sp = int.from_bytes(data[0:4], "little")
        pc = int.from_bytes(data[4:8], "little")
        if not (0x20000000 <= sp <= 0x20020000 and pc & 1 and 0x08000000 <= pc < 0x08000000 + BUCKET_FW_MAX):
            return None, "not a bucket firmware image (it doesn't start like one)"
        field = lambda a, b: data[at + a:at + b].split(b"\0")[0].decode("ascii", "replace")
        return (field(16, 28), field(28, 40), field(40, 52)), None

    def upload_bucket_firmware(self, path: str, progress: Optional[Callable[[float], None]] = None,
                               cancel: Optional[threading.Event] = None) -> tuple[bool, str]:
        """Send a bucket firmware image (.bin) to the master, which keeps it on its SD card as BUCKET.BIN;
        UPDATE on the master's screen then installs it on the buckets. Runs in the caller's thread."""
        if not self.is_connected:  # the port itself (the app's "connected" flag also drops after one missed ack)
            return False, "Not connected: open the Connect window and connect to the console first."
        try:
            with open(path, "rb") as f:
                data = f.read()
        except OSError as e:
            return False, f"Couldn't read the file: {e}"
        info, problem = self.bucket_firmware_info(data)
        if info is None:
            return False, problem
        size, crc = len(data), zlib.crc32(data) & 0xFFFFFFFF
        reply = self._fw_request(f"fw open {size} {crc}", lambda r: r.startswith("ok"), timeout=3.0)
        if reply is None:
            return False, "The console didn't answer (is it the master, with v1.08 or later?)"
        if reply.startswith("err"):
            return False, f"The console said: {reply[4:] or 'error'}"
        offset = 0
        while offset < size:
            if cancel is not None and cancel.is_set():
                self._fw_request("fw abort", lambda r: r.startswith("ok"), timeout=2.0, tries=1)
                return False, "Cancelled"
            chunk = data[offset:offset + BUCKET_FW_CHUNK]
            encoded = base64.b64encode(chunk).decode("ascii")
            reply = self._fw_request(f"fw d {offset} {encoded}", lambda r: r.startswith("ack "), timeout=2.0, tries=5)
            if reply is None:
                return False, f"The console stopped answering at {offset} of {size} bytes"
            if reply.startswith("err"):
                return False, f"The console said: {reply[4:] or 'error'}"
            try:
                offset = int(reply.split()[1])  # where it wants the next part from (repeats are harmless)
            except (IndexError, ValueError):
                return False, f"Unexpected reply: {reply}"
            if progress is not None:
                progress(min(offset / size, 1.0))
        reply = self._fw_request("fw close", lambda r: r.startswith("done"), timeout=15.0, tries=1)
        if reply is None:
            return False, "The console didn't confirm the file"
        if reply.startswith("err"):
            return False, f"The console said: {reply[4:] or 'error'}"
        version, date, time_ = (reply[5:].split("|") + ["", "", ""])[:3]
        return True, f"{version} (built {date} {time_}) is on the console. Press UPDATE on its screen to install it."

    def _listen_loop(self):
        """Background thread worker for reading incoming messages from the STM32.
        read() returns as soon as the first byte arrives (or after the short timeout), so a reply
        is picked up the moment it lands rather than on the next poll. It runs without _lock:
        pyserial can read on one thread while send() writes on another."""
        ser = self._ser
        while self._running and ser is not None:
            try:
                data = ser.read(max(1, ser.in_waiting))
                if data and ser.in_waiting:
                    data += ser.read(ser.in_waiting)  # the rest of a reply that was still arriving
            except Exception as e:
                if self._running:
                    self._lost_connection(e)
                return
            if not data:
                continue
            try:
                text = data.decode("utf-8", errors="replace")
                self._process_ack_data(text)
                self._process_fw_data(text)
                if self.on_receive:
                    self.on_receive(data)
            except Exception as e:
                # a bug in a handler mustn't stop the reader
                if self.on_error:
                    self.on_error(f"Error handling received data: {e}")

    def _lost_connection(self, error):
        """The port stopped working (e.g. the console was unplugged): close it and say so, once."""
        with self._lock:
            ser, self._ser = self._ser, None
            self._running = False
        if ser is None:
            return  # already handled, or disconnect() got there first
        try:
            ser.close()
        except Exception:
            pass
        msg = f"Connection lost ({error})"
        if self.on_status_change:
            self.on_status_change(msg)
        if self.on_disconnect:
            self.on_disconnect(msg)
