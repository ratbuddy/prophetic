"""Minimal Intech Grid serial link (Windows, no pyserial): open a module's USB serial port, frame and parse
Grid protocol packets. Layout from intechstudio/grid-protocol (grid_protocol_bot.json, grid-protocol.ts).

Packet: SOH BRC LEN(4) ID(2) SESSION(2) SX(2) SY(2) DX(2) DY(2) ROT(1) PORTROT(1) MSGAGE(2) EOB, then one or
more classes STX CLASS(3) INSTR(1) params ETX, then EOT and a 2-hex-digit XOR checksum, all hex text; LF ends it.
"""
import ctypes
import ctypes.wintypes as wt
import time

SOH, STX, ETX, EOT, EOB, BRC, LF = 0x01, 0x02, 0x03, 0x04, 0x17, 0x0F, 0x0A
INSTR = {0xA: "ACK", 0xB: "NACK", 0xC: "CHECK", 0xD: "REPORT", 0xE: "EXECUTE", 0xF: "FETCH"}
CLASS = {0x000: "MIDI", 0x010: "HEARTBEAT", 0x020: "DEBUGTEXT", 0x030: "PAGEACTIVE", 0x060: "CONFIG",
         0x061: "PAGESTORE", 0x062: "NVMERASE", 0x063: "PAGEDISCARD", 0x064: "PAGECLEAR"}
PROTOCOL_VERSION = (1, 5, 8)

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
GENERIC_READ, GENERIC_WRITE, OPEN_EXISTING = 0x80000000, 0x40000000, 3
INVALID = wt.HANDLE(-1).value


class DCB(ctypes.Structure):
    _fields_ = [("DCBlength", wt.DWORD), ("BaudRate", wt.DWORD), ("flags", wt.DWORD), ("wReserved", wt.WORD),
                ("XonLim", wt.WORD), ("XoffLim", wt.WORD), ("ByteSize", ctypes.c_ubyte), ("Parity", ctypes.c_ubyte),
                ("StopBits", ctypes.c_ubyte), ("XonChar", ctypes.c_char), ("XoffChar", ctypes.c_char),
                ("ErrorChar", ctypes.c_char), ("EofChar", ctypes.c_char), ("EvtChar", ctypes.c_char),
                ("wReserved1", wt.WORD)]


class COMMTIMEOUTS(ctypes.Structure):
    _fields_ = [("ReadIntervalTimeout", wt.DWORD), ("ReadTotalTimeoutMultiplier", wt.DWORD),
                ("ReadTotalTimeoutConstant", wt.DWORD), ("WriteTotalTimeoutMultiplier", wt.DWORD),
                ("WriteTotalTimeoutConstant", wt.DWORD)]


k32.CreateFileW.restype = wt.HANDLE
k32.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, wt.LPVOID, wt.DWORD, wt.DWORD, wt.HANDLE]
for f in ("GetCommState", "SetCommState", "SetCommTimeouts", "EscapeCommFunction", "CloseHandle", "PurgeComm"):
    getattr(k32, f).restype = wt.BOOL


class Port:
    def __init__(self, name, baud=2000000):
        self.h = k32.CreateFileW("\\\\.\\" + name, GENERIC_READ | GENERIC_WRITE, 0, None, OPEN_EXISTING, 0, None)
        if self.h == INVALID or self.h is None:
            raise OSError(ctypes.get_last_error(), "cannot open " + name)
        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        k32.GetCommState(self.h, ctypes.byref(dcb))
        dcb.BaudRate, dcb.ByteSize, dcb.Parity, dcb.StopBits = baud, 8, 0, 0
        dcb.flags = 0x1 | (0x1 << 4) | (0x1 << 12)   # fBinary, DTR enable, RTS enable
        if not k32.SetCommState(self.h, ctypes.byref(dcb)):
            raise OSError(ctypes.get_last_error(), "SetCommState")
        t = COMMTIMEOUTS(0xFFFFFFFF, 0xFFFFFFFF, 50, 0, 2000)   # reads return within 50 ms
        k32.SetCommTimeouts(self.h, ctypes.byref(t))
        k32.EscapeCommFunction(self.h, 5)   # SETDTR
        k32.EscapeCommFunction(self.h, 3)   # SETRTS
        k32.PurgeComm(self.h, 0x0008 | 0x0004)
        self.buf = bytearray()

    def write(self, data):
        n = wt.DWORD()
        if not k32.WriteFile(self.h, bytes(data), len(data), ctypes.byref(n), None) or n.value != len(data):
            raise OSError(ctypes.get_last_error(), "WriteFile")

    def read(self):
        b = ctypes.create_string_buffer(4096)
        n = wt.DWORD()
        k32.ReadFile(self.h, b, 4096, ctypes.byref(n), None)
        return b.raw[: n.value]

    def packets(self, seconds):
        """yield parsed packets for up to `seconds`"""
        end = time.time() + seconds
        while time.time() < end:
            self.buf += self.read()
            while LF in self.buf:
                i = self.buf.index(LF)
                raw, self.buf = bytes(self.buf[:i]), self.buf[i + 1:]
                try:
                    p = parse(raw)
                except ValueError:   # garbled header
                    p = None
                if p:
                    yield p

    def close(self):
        k32.CloseHandle(self.h)


def hexint(b):
    return int(b.decode("ascii"), 16)


def parse(raw):
    """dict(sx, sy, classes=[(name, instr, params bytes)]) or None if not a valid packet"""
    s = raw.find(bytes([SOH, BRC]))
    if s < 0 or len(raw) < s + 26:
        return None
    raw = raw[s:]
    if len(raw) >= 2 and raw[-3:-2] == bytes([EOT]):
        body, ck = raw[:-2], raw[-2:]
        x = 0
        for c in body:
            x ^= c
        if f"{x:02x}".encode() != ck.lower():
            return None
    if raw[22] != EOB:
        return None
    out = {"sx": hexint(raw[10:12]) - 127, "sy": hexint(raw[12:14]) - 127, "id": hexint(raw[6:8]), "classes": []}
    i = 23
    try:
        while i < len(raw) and raw[i] == STX:
            j = raw.index(ETX, i)
            sec = raw[i:j]   # STX at 0, class 1..3, instr 4, params 5..
            out["classes"].append((CLASS.get(hexint(sec[1:4]), hex(hexint(sec[1:4]))),
                                   INSTR.get(hexint(sec[4:5]), "?"), sec[5:]))
            i = j + 1
    except ValueError:   # a packet cut short or garbled (no ETX, not hex): drop it
        return None
    return out


_id = [0]


def packet(dx, dy, sections):
    """sections: [(class_code, instr_code, params bytes)]; dx/dy None = global"""
    _id[0] = (_id[0] + 1) % 256
    brc = bytearray([SOH, BRC]) + b"0000"
    brc += f"{_id[0]:02x}".encode()            # ID
    brc += b"00" + b"00" + b"00"               # SESSION, SX, SY
    brc += f"{0 if dx is None else dx + 127:02x}{0 if dy is None else dy + 127:02x}".encode()
    brc += b"0" + b"0" + b"00" + bytes([EOB])  # ROT, PORTROT, MSGAGE
    body = bytearray()
    for code, instr, params in sections:
        body += bytes([STX]) + f"{code:03x}{instr:x}".encode() + params + bytes([ETX])
    msg = brc + body + bytes([EOT])
    msg[2:6] = f"{len(msg):04x}".encode()
    x = 0
    for c in msg:
        x ^= c
    return bytes(msg) + f"{x:02x}".encode() + bytes([LF])


def config_params(page, element, event, action=None):
    v = "".join(f"{n:02x}" for n in PROTOCOL_VERSION)
    a = (action or "").encode("ascii")
    return f"{v}{page:02x}{element:02x}{event:02x}{len(a):04x}".encode() + a
