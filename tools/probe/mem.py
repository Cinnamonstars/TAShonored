"""Read-only access to a running 32-bit Dishonored.exe from (64-bit) Python."""
import ctypes
import ctypes.wintypes as wt
import struct
import subprocess

PROCESS_VM_READ = 0x0010
PROCESS_QUERY_INFORMATION = 0x0400
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]

EXE_BASE = 0x400000


def find_pid(name="Dishonored.exe"):
    out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {name}", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if parts and parts[0].lower() == name.lower():
            return int(parts[1])
    raise SystemExit("Dishonored.exe not running")


class Proc:
    def __init__(self):
        self.pid = find_pid()
        self.h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, self.pid)
        if not self.h:
            raise SystemExit(f"OpenProcess failed: {ctypes.get_last_error()}")

    def read(self, addr, size):
        buf = ctypes.create_string_buffer(size)
        n = ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.h, ctypes.c_void_p(addr), buf, size, ctypes.byref(n)) or n.value != size:
            return None
        return buf.raw

    def u32(self, addr):
        b = self.read(addr, 4)
        return None if b is None else struct.unpack("<I", b)[0]

    def i32(self, addr):
        b = self.read(addr, 4)
        return None if b is None else struct.unpack("<i", b)[0]

    def f32(self, addr):
        b = self.read(addr, 4)
        return None if b is None else struct.unpack("<f", b)[0]

    def read_region_safe(self, start, size, page=0x1000):
        """Read a large region; unreadable pages come back as zeros."""
        out = bytearray()
        for a in range(start, start + size, page):
            b = self.read(a, page)
            out += b if b is not None else b"\0" * page
        return bytes(out)

    def cstr(self, addr, maxlen=128, wide=False):
        b = self.read(addr, maxlen * (2 if wide else 1))
        if b is None:
            return None
        if wide:
            s = b.decode("utf-16-le", "replace")
        else:
            s = b.decode("latin-1")
        return s.split("\0", 1)[0]
