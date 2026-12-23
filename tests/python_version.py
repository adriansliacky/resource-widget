"""Resource readout on the portrait monitor, click-through: a panel on the wallpaper
behind all windows, and one line in the empty lower half of that monitor's taskbar.

pythonw -B resource-widget.py            run
python  -B resource-widget.py --png F    render one frame to F and exit
"""
import collections
import ctypes as C
import logging
import logging.handlers
import os
import sys
import time
from ctypes import wintypes as W

from PIL import Image, ImageDraw, ImageFont

INTERVAL_MS = 2000
WIDTH, HEIGHT, ROW = 480, 580, 112
MARGIN_RIGHT, MARGIN_TOP = 50, 60
HISTORY = 70  # samples per graph, a bit over two minutes
# Taskbar strip: STRIP_LEFT clears Start; the tray edge and icons wrapped to the lower row are read live.
STRIP_LEFT, STRIP_HEIGHT, TWO_ROW_TASKBAR, STRIP_PAD = 56, 34, 70, 8
STRIP_DROP = ("NET", "VRAM", "RAM", "CPU")  # given up in this order when room runs short
# Fixed cell widths, so nothing shifts as the numbers change.
CELLS = {"GPU": 112, "VRAM": 92, "CPU": 80, "RAM": 92, "NET": 88}
ACCENT = (150, 190, 215, 255)  # the underline of running apps on this taskbar
GB = 1024 ** 3

u32, g32, k32 = C.WinDLL("user32", use_last_error=True), C.WinDLL("gdi32"), C.WinDLL("kernel32", use_last_error=True)


def sig(dll, name, res, *args):
    f = getattr(dll, name)
    f.restype, f.argtypes = res, args
    return f


# ---------------------------------------------------------------- readings

class NvMem(C.Structure):
    _fields_ = [("total", C.c_ulonglong), ("free", C.c_ulonglong), ("used", C.c_ulonglong)]


class Gpu:
    def __init__(self):
        self.dll = C.WinDLL("nvml.dll")
        if self.dll.nvmlInit_v2():
            raise OSError("nvmlInit failed")

    def read(self):
        d, h = self.dll, C.c_void_p()
        util, temp, mw, mem = (C.c_uint * 2)(), C.c_uint(), C.c_uint(), NvMem()
        # Fetch the handle each time: it goes stale after a driver reset or update.
        rc = (d.nvmlDeviceGetHandleByIndex_v2(0, C.byref(h))
              or d.nvmlDeviceGetUtilizationRates(h, util)
              or d.nvmlDeviceGetTemperature(h, 0, C.byref(temp))
              or d.nvmlDeviceGetPowerUsage(h, C.byref(mw))
              or d.nvmlDeviceGetMemoryInfo(h, C.byref(mem)))
        if rc:
            raise OSError(f"NVML error {rc}")
        return util[0], temp.value, mw.value / 1000, mem.used, mem.total


class PdhValue(C.Structure):
    _fields_ = [("status", W.DWORD), ("value", C.c_double)]


class Cpu:
    """The same counters Task Manager uses for utilisation and clock speed."""

    def __init__(self):
        self.pdh = C.WinDLL("pdh")
        self.query = C.c_void_p()
        self.last = None
        self.pdh.PdhOpenQueryW(None, None, C.byref(self.query))
        self.util, self.perf, self.base = (self._add(n) for n in
                                           ("% Processor Utility", "% Processor Performance", "Processor Frequency"))
        self.pdh.PdhCollectQueryData(self.query)
        time.sleep(0.2)  # rate counters fail if the two samples are too close together

    def _add(self, name):
        handle = C.c_void_p()
        rc = self.pdh.PdhAddEnglishCounterW(self.query, rf"\Processor Information(_Total)\{name}", None, C.byref(handle))
        if rc:
            raise OSError(f"PDH counter {name}: {rc:#x}")
        return handle

    def _get(self, handle):
        v = PdhValue()
        # 0x200 = double, 0x8000 = do not cap at 100 (performance exceeds it when boosting)
        rc = self.pdh.PdhGetFormattedCounterValue(handle, 0x8200, None, C.byref(v))
        if rc:
            raise OSError(f"PDH read: {rc & 0xFFFFFFFF:#x}")
        return v.value

    def read(self):
        self.pdh.PdhCollectQueryData(self.query)
        try:
            self.last = min(self._get(self.util), 100), self._get(self.base) * self._get(self.perf) / 100 / 1000
        except OSError as error:
            # Windows now and then hands back a sample pair it cannot compute
            # (PDH_CALC_NEGATIVE_DENOMINATOR); the next one is fine.
            if "0x800007d6" not in str(error) or self.last is None:
                raise
        return self.last


class MemStatus(C.Structure):
    _fields_ = [("length", W.DWORD), ("load", W.DWORD)] + [(n, C.c_ulonglong) for n in
                ("total", "avail", "pf_total", "pf_avail", "v_total", "v_avail", "ext")]


def read_ram():
    m = MemStatus(length=C.sizeof(MemStatus))
    if not k32.GlobalMemoryStatusEx(C.byref(m)):
        raise C.WinError(C.get_last_error())
    return m.total - m.avail, m.total


class IfRow(C.Structure):  # MIB_IF_ROW2
    _fields_ = [("luid", C.c_ulonglong), ("index", W.ULONG), ("guid", C.c_byte * 16),
                ("alias", W.WCHAR * 257), ("descr", W.WCHAR * 257), ("addr_len", W.ULONG),
                ("addr", C.c_byte * 32), ("perm_addr", C.c_byte * 32), ("mtu", W.ULONG), ("type", W.ULONG),
                ("tunnel", C.c_int), ("media", C.c_int), ("phys_medium", C.c_int), ("access", C.c_int),
                ("direction", C.c_int), ("flags", C.c_ubyte), ("oper", C.c_int), ("admin", C.c_int),
                ("connect", C.c_int), ("network_guid", C.c_byte * 16), ("conn_type", C.c_int),
                ("tx_speed", C.c_ulonglong), ("rx_speed", C.c_ulonglong), ("in_octets", C.c_ulonglong),
                ("in_rest", C.c_ulonglong * 7), ("out_octets", C.c_ulonglong), ("out_rest", C.c_ulonglong * 9)]


class Net:
    """Bytes per second on physical adapters only, so VPN traffic is not counted twice."""

    def __init__(self):
        self.ip = C.WinDLL("iphlpapi")
        self.ip.FreeMibTable.argtypes = [C.c_void_p]
        self.last = self._totals()

    def _totals(self):
        table = C.c_void_p()
        if self.ip.GetIfTable2(C.byref(table)):
            raise OSError("GetIfTable2 failed")
        try:
            count = W.ULONG.from_address(table.value).value
            rows = (IfRow * count).from_address(table.value + 8)
            # flags bit 0 = HardwareInterface; bit 1 = FilterInterface (duplicate counters)
            return {r.luid: (r.in_octets, r.out_octets) for r in rows if r.flags & 3 == 1}, time.monotonic()
        finally:
            self.ip.FreeMibTable(table)

    def read(self):
        now = self._totals()
        (old, t0), (new, t1) = self.last, now
        self.last = now
        return rates(old, new, t1 - t0)


def rates(old, new, seconds):
    """Down and up bytes/s; adapters that appeared or reset contribute nothing."""
    down = up = 0
    for key, (rx, tx) in new.items():
        if key in old and seconds > 0:
            down += max(rx - old[key][0], 0)
            up += max(tx - old[key][1], 0)
    return (down / seconds, up / seconds) if seconds > 0 else (0, 0)


def speed(bps):
    if bps >= 1024 ** 2:
        return f"{bps / 1024 ** 2:.1f} MB/s"
    return f"{bps / 1024:.0f} KB/s"


# ---------------------------------------------------------------- drawing

def ui_font(size, style):
    """Windows 11's interface font, the one the taskbar and its flyouts use."""
    f = ImageFont.truetype(os.path.join(os.environ["WINDIR"], "Fonts", "SegUIVar.ttf"), size)
    f.set_variation_by_name(style)
    return f


class Panel:
    def __init__(self):
        self.label, self.detail = ui_font(15, "Semibold Small"), ui_font(14, "Regular Small")
        self.value = ui_font(30, "Semibold Display")
        self.key, self.figure = ui_font(13, "Semibold Small"), ui_font(18, "Semibold Text")
        self.net = ui_font(13, "Regular Small")
        self.history = collections.defaultdict(lambda: collections.deque(maxlen=HISTORY))
        self.sources = {}
        self.failed = set()

    def _read(self, name, factory):
        """One reading; None (and one log line) if it fails, so the row says so."""
        try:
            if name not in self.sources:
                self.sources[name] = factory()
            result = self.sources[name]()
            self.failed.discard(name)
            return result
        except Exception:
            self.sources.pop(name, None)
            if name not in self.failed:
                self.failed.add(name)
                logging.exception("Reading %s failed", name)
            return None

    def read(self):
        gpu = self._read("gpu", lambda: Gpu().read)
        cpu = self._read("cpu", lambda: Cpu().read)
        ram = self._read("ram", lambda: read_ram)
        net = self._read("net", lambda: Net().read)
        return gpu, cpu, ram, net

    def rows(self, readings):
        gpu, cpu, ram, net = readings
        na = ("unavailable", "", None)
        yield ("GPU", *((f"{gpu[0]}%", f"{gpu[1]} °C  ·  {gpu[2]:.0f} W", gpu[0] / 100) if gpu else na))
        yield ("VRAM", *((f"{gpu[3] / GB:.1f} / {gpu[4] / GB:.0f} GB", "", gpu[3] / gpu[4]) if gpu else na))
        yield ("CPU", *((f"{cpu[0]:.0f}%", f"{cpu[1]:.1f} GHz", cpu[0] / 100) if cpu else na))
        yield ("RAM", *((f"{ram[0] / GB:.1f} / {ram[1] / GB:.0f} GB", "", ram[0] / ram[1]) if ram else na))
        yield ("Network", *((f"↓ {speed(net[0])}", f"↑ {speed(net[1])}", net[0]) if net else na))

    def render(self, readings):
        # A flyout-like card, the same greys and blue as the taskbar strip.
        card = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
        ImageDraw.Draw(card).rounded_rectangle((0, 0, WIDTH - 1, HEIGHT - 1), radius=12,
                                               fill=(30, 30, 30, 205), outline=(255, 255, 255, 28))
        # Translucent parts go on their own layers: drawing them straight on would cut holes in the card.
        shade, ink = (Image.new("RGBA", card.size, (0, 0, 0, 0)) for _ in range(2))
        s, d = ImageDraw.Draw(shade), ImageDraw.Draw(ink)
        left, right = 24, WIDTH - 24
        for i, (name, value, detail, level) in enumerate(self.rows(readings)):
            y = 18 + i * ROW
            d.text((left, y + 18), name, font=self.label, fill=(190, 190, 190, 255), anchor="ls")
            d.text((right, y + 26), value, font=self.value, fill=(255, 255, 255, 255), anchor="rs")
            if detail:
                d.text((left, y + 38), detail, font=self.detail, fill=(150, 150, 150, 255), anchor="ls")
            if level is None:
                continue
            h = self.history[name]
            h.append(level)
            top = max(max(h), 1024 ** 2) if name == "Network" else 1
            step = (right - left) / (HISTORY - 1)
            points = [(right - (len(h) - 1 - k) * step, y + 86 - min(v / top, 1) * 36) for k, v in enumerate(h)]
            if len(points) > 1:
                s.polygon(points + [(right, y + 87), (points[0][0], y + 87)], fill=ACCENT[:3] + (30,))
                d.line(points, fill=ACCENT, width=2, joint="curve")
            if name != "Network":  # a transfer speed has no full mark
                s.rounded_rectangle((left, y + 92, right, y + 95), radius=2, fill=(255, 255, 255, 30))
                d.rounded_rectangle((left, y + 92, left + max(round((right - left) * min(level, 1)), 3), y + 95),
                                    radius=2, fill=ACCENT)
        card.alpha_composite(shade)
        card.alpha_composite(ink)
        return card

    def strip(self, readings, width):
        """One row of cells no wider than width, or None if not even one fits."""
        items = fit(strip_items(*readings), CELLS, width)
        if not items:
            return None
        im = Image.new("RGBA", (width, STRIP_HEIGHT), (0, 0, 0, 1))
        d = ImageDraw.Draw(im)
        used = sum(CELLS[n] for n, _, _ in items)
        gap = min((width - used) / max(len(items) - 1, 1), 30)
        x = round((width - used - gap * (len(items) - 1)) / 2)
        label, bright = (190, 190, 190, 255), (255, 255, 255, 255)
        for name, value, level in items:
            end = x + CELLS[name]
            if name == "NET":  # two quiet lines, like the clock beside it
                for y, arrow, text in ((9, "↓", value[0]), (25, "↑", value[1])):
                    d.text((end, y), text, font=self.net, fill=(230, 230, 230, 255), anchor="rm")
                    d.text((end - d.textlength(text, font=self.net) - 5, y), arrow, font=self.net,
                           fill=ACCENT, anchor="rm")
            else:
                d.text((x, 23), name, font=self.key, fill=label, anchor="ls")
                d.text((end, 23), value, font=self.figure, fill=bright, anchor="rs")
                d.rounded_rectangle((x, 29, end - 1, 31), radius=1, fill=(255, 255, 255, 30))
                if level:
                    d.rounded_rectangle((x, 29, x + max(round((CELLS[name] - 1) * min(level, 1)), 2), 31),
                                        radius=1, fill=ACCENT)
            x = round(end + gap)
        return im


def fit(items, widths, room, min_gap=16):
    """Drop the least important readings until the rest fit in room."""
    keep = list(items)
    for name in STRIP_DROP + ("GPU",):
        if sum(widths[i[0]] for i in keep) + min_gap * max(len(keep) - 1, 0) <= room:
            break
        keep = [i for i in keep if i[0] != name]
    return keep


def used_width(icons):
    """How far icons reach into the lower row of a picture of the icon area (blank = all zero)."""
    box = icons.crop((0, icons.height // 2 + 4, icons.width, icons.height)).getbbox(alpha_only=False)
    return box[2] if box else 0


def strip_items(gpu, cpu, ram, net):
    """(name, value, meter level) for each cell; level is None when there is nothing to draw."""
    return [("GPU", f"{gpu[0]}%  {gpu[1]}°" if gpu else "–", gpu[0] / 100 if gpu else None),
            ("VRAM", f"{gpu[3] / GB:.1f} G" if gpu else "–", gpu[3] / gpu[4] if gpu else None),
            ("CPU", f"{cpu[0]:.0f}%" if cpu else "–", cpu[0] / 100 if cpu else None),
            ("RAM", f"{ram[0] / GB:.1f} G" if ram else "–", ram[0] / ram[1] if ram else None),
            ("NET", (speed(net[0]), speed(net[1])) if net else ("–", "–"), None)]


# ---------------------------------------------------------------- window

WNDPROC = C.WINFUNCTYPE(C.c_ssize_t, W.HWND, W.UINT, W.WPARAM, W.LPARAM)


class WndClass(C.Structure):
    _fields_ = [("style", W.UINT), ("proc", WNDPROC), ("cls_extra", C.c_int), ("wnd_extra", C.c_int),
                ("instance", W.HINSTANCE), ("icon", W.HICON), ("cursor", W.HANDLE), ("brush", W.HBRUSH),
                ("menu", W.LPCWSTR), ("name", W.LPCWSTR)]


class WindowPos(C.Structure):
    _fields_ = [("hwnd", W.HWND), ("after", W.HWND), ("x", C.c_int), ("y", C.c_int),
                ("cx", C.c_int), ("cy", C.c_int), ("flags", W.UINT)]


class BitmapHeader(C.Structure):
    _fields_ = [("size", W.DWORD), ("width", W.LONG), ("height", W.LONG), ("planes", W.WORD), ("bits", W.WORD),
                ("compression", W.DWORD), ("image_size", W.DWORD), ("xppm", W.LONG), ("yppm", W.LONG),
                ("used", W.DWORD), ("important", W.DWORD)]


class Blend(C.Structure):
    _fields_ = [("op", C.c_ubyte), ("flags", C.c_ubyte), ("alpha", C.c_ubyte), ("format", C.c_ubyte)]


DefWindowProc = sig(u32, "DefWindowProcW", C.c_ssize_t, W.HWND, W.UINT, W.WPARAM, W.LPARAM)
CreateWindowEx = sig(u32, "CreateWindowExW", W.HWND, W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD, C.c_int, C.c_int,
                     C.c_int, C.c_int, W.HWND, W.HMENU, W.HINSTANCE, W.LPVOID)
FindWindow = sig(u32, "FindWindowW", W.HWND, W.LPCWSTR, W.LPCWSTR)
IsWindow = sig(u32, "IsWindow", W.BOOL, W.HWND)
ShowWindow = sig(u32, "ShowWindow", W.BOOL, W.HWND, C.c_int)
SetWindowPos = sig(u32, "SetWindowPos", W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)
SetTimer = sig(u32, "SetTimer", C.c_size_t, W.HWND, C.c_size_t, W.UINT, C.c_void_p)
GetDC = sig(u32, "GetDC", W.HDC, W.HWND)
ReleaseDC = sig(u32, "ReleaseDC", C.c_int, W.HWND, W.HDC)
CreateCompatibleDC = sig(g32, "CreateCompatibleDC", W.HDC, W.HDC)
CreateDIBSection = sig(g32, "CreateDIBSection", W.HBITMAP, W.HDC, C.c_void_p, W.UINT, C.POINTER(C.c_void_p),
                       W.HANDLE, W.DWORD)
SelectObject = sig(g32, "SelectObject", W.HGDIOBJ, W.HDC, W.HGDIOBJ)
DeleteObject = sig(g32, "DeleteObject", W.BOOL, W.HGDIOBJ)
DeleteDC = sig(g32, "DeleteDC", W.BOOL, W.HDC)
UpdateLayeredWindow = sig(u32, "UpdateLayeredWindow", W.BOOL, W.HWND, W.HDC, C.POINTER(W.POINT), C.POINTER(W.SIZE),
                          W.HDC, C.POINTER(W.POINT), W.COLORREF, C.POINTER(Blend), W.DWORD)
FindWindowEx = sig(u32, "FindWindowExW", W.HWND, W.HWND, W.HWND, W.LPCWSTR, W.LPCWSTR)
GetWindowRect = sig(u32, "GetWindowRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
GetForegroundWindow = sig(u32, "GetForegroundWindow", W.HWND)
GetClassName = sig(u32, "GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
MonitorFromWindow = sig(u32, "MonitorFromWindow", W.HMONITOR, W.HWND, W.DWORD)
PrintWindow = sig(u32, "PrintWindow", W.BOOL, W.HWND, W.HDC, W.UINT)
MONITORPROC = C.WINFUNCTYPE(W.BOOL, W.HMONITOR, W.HDC, C.POINTER(W.RECT), W.LPARAM)


def portrait_origin():
    """Top-left of the panel on the first portrait monitor, or None if there is none."""
    found = []

    def each(_monitor, _dc, rect, _data):
        r = rect.contents
        if r.bottom - r.top > r.right - r.left:
            found.append((r.right - WIDTH - MARGIN_RIGHT, r.top + MARGIN_TOP))
        return True

    u32.EnumDisplayMonitors(None, None, MONITORPROC(each), 0)
    return found[0] if found else None


class MonitorInfo(C.Structure):
    _fields_ = [("size", W.DWORD), ("monitor", W.RECT), ("work", W.RECT), ("flags", W.DWORD)]


def portrait_taskbar():
    """(handle, rect) of a two-row horizontal taskbar on a portrait monitor, else None."""
    bar = None
    while True:
        bar = FindWindowEx(None, bar, "Shell_SecondaryTrayWnd", None)
        if not bar:
            return None
        r, info = W.RECT(), MonitorInfo(size=C.sizeof(MonitorInfo))
        GetWindowRect(bar, C.byref(r))
        u32.GetMonitorInfoW(C.c_void_p(MonitorFromWindow(bar, 2)), C.byref(info))
        m = info.monitor
        if m.bottom - m.top > m.right - m.left and r.bottom - r.top >= TWO_ROW_TASKBAR and r.right - r.left > r.bottom - r.top:
            return bar, r


def fullscreen_on(bar):
    """True when the active window covers the taskbar's whole monitor (video, game)."""
    fg = GetForegroundWindow()
    if not fg or MonitorFromWindow(fg, 2) != MonitorFromWindow(bar, 2):
        return False
    name = C.create_unicode_buffer(64)
    GetClassName(fg, name, 64)
    if name.value in ("Progman", "WorkerW", "Shell_SecondaryTrayWnd"):
        return False
    r, info = W.RECT(), MonitorInfo(size=C.sizeof(MonitorInfo))
    GetWindowRect(fg, C.byref(r))
    u32.GetMonitorInfoW(C.c_void_p(MonitorFromWindow(bar, 2)), C.byref(info))
    m = info.monitor
    return r.left <= m.left and r.top <= m.top and r.right >= m.right and r.bottom >= m.bottom


def icon_area(bar):
    """(rect, picture) of the taskbar's app icons, painted by the taskbar itself, so without the strip."""
    task_list = FindWindowEx(FindWindowEx(bar, None, "WorkerW", None), None, "MSTaskListWClass", None)
    r = W.RECT()
    if not task_list or not GetWindowRect(task_list, C.byref(r)):
        raise OSError("task list window not found")
    w, h = r.right - r.left, r.bottom - r.top
    screen = GetDC(None)
    memory = CreateCompatibleDC(screen)
    header = BitmapHeader(size=C.sizeof(BitmapHeader), width=w, height=-h, planes=1, bits=32)
    bits = C.c_void_p()
    bitmap = CreateDIBSection(memory, C.byref(header), 0, C.byref(bits), None, 0)
    try:
        if not bitmap:
            raise OSError("CreateDIBSection failed")
        previous = SelectObject(memory, bitmap)
        ok = PrintWindow(task_list, memory, 0)
        image = Image.frombytes("RGBA", (w, h), C.string_at(bits, w * h * 4), "raw", "BGRA")
        SelectObject(memory, previous)
        if not ok:
            raise OSError("PrintWindow failed")
        return r, image
    finally:
        DeleteObject(bitmap)
        DeleteDC(memory)
        ReleaseDC(None, screen)


def paint(hwnd, image, origin):
    w, h = image.size
    screen = GetDC(None)
    memory = CreateCompatibleDC(screen)
    header = BitmapHeader(size=C.sizeof(BitmapHeader), width=w, height=-h, planes=1, bits=32)
    bits = C.c_void_p()
    bitmap = CreateDIBSection(memory, C.byref(header), 0, C.byref(bits), None, 0)
    try:
        if not bitmap:
            raise OSError("CreateDIBSection failed")
        data = image.convert("RGBa").tobytes("raw", "BGRa")  # premultiplied
        C.memmove(bits, data, len(data))
        previous = SelectObject(memory, bitmap)
        UpdateLayeredWindow(hwnd, screen, C.byref(W.POINT(*origin)), C.byref(W.SIZE(w, h)), memory,
                            C.byref(W.POINT(0, 0)), 0, C.byref(Blend(0, 0, 255, 1)), 2)
        SelectObject(memory, previous)
    finally:
        DeleteObject(bitmap)
        DeleteDC(memory)
        ReleaseDC(None, screen)


def run():
    k32.CreateMutexW(None, False, "ResourceWidget.Python")
    if C.get_last_error() == 183:  # already running
        return
    panel = Panel()

    def proc(hwnd, msg, wparam, lparam):
        if msg == 0x46:  # WM_WINDOWPOSCHANGING: never come above other windows
            pos = WindowPos.from_address(lparam)
            pos.after, pos.flags = 1, pos.flags & ~0x4
        return DefWindowProc(hwnd, msg, wparam, lparam)

    cls = WndClass(proc=WNDPROC(proc), instance=None, name="ResourceWidget")
    if not u32.RegisterClassW(C.byref(cls)):
        raise C.WinError(C.get_last_error())

    def create():
        # Owned by the desktop, so "Show desktop" leaves it visible.
        # Styles: layered, click-through, tool window (no taskbar/Alt+Tab), never activated.
        hwnd = CreateWindowEx(0x80000 | 0x20 | 0x80 | 0x08000000, "ResourceWidget", "Resource widget", 0x80000000,
                              0, 0, WIDTH, HEIGHT, FindWindow("Progman", None), None, None, None)
        if not hwnd:
            raise C.WinError(C.get_last_error())
        ShowWindow(hwnd, 4)
        SetWindowPos(hwnd, 1, 0, 0, 0, 0, 0x13)
        SetTimer(hwnd, 1, INTERVAL_MS, None)
        return hwnd

    strip_cls = WndClass(proc=WNDPROC(DefWindowProc), instance=None, name="ResourceStrip")
    if not u32.RegisterClassW(C.byref(strip_cls)):
        raise C.WinError(C.get_last_error())

    hwnd, msg = None, W.MSG()
    strip = {"hwnd": None, "owner": None}

    def tick_strip(readings):
        found = portrait_taskbar()
        if not found or fullscreen_on(found[0]):
            if strip["hwnd"]:
                ShowWindow(strip["hwnd"], 0)
            return
        bar, r = found
        if not (strip["hwnd"] and IsWindow(strip["hwnd"]) and strip["owner"] == bar):
            if strip["hwnd"] and IsWindow(strip["hwnd"]):
                u32.DestroyWindow(C.c_void_p(strip["hwnd"]))
            # Owned by the taskbar, so it stays just above it; same click-through styles plus topmost.
            strip["hwnd"] = CreateWindowEx(0x80000 | 0x20 | 0x80 | 0x08000000 | 0x8, "ResourceStrip",
                                           "Resource strip", 0x80000000, 0, 0, 1, 1, bar, None, None, None)
            strip["owner"] = bar
            if not strip["hwnd"]:
                raise C.WinError(C.get_last_error())
        top = r.bottom - STRIP_HEIGHT - 2
        image = None
        icons = panel._read("taskbar", lambda: lambda: icon_area(strip["owner"]))
        tray = FindWindowEx(bar, None, "TrayNotifyWnd", None)
        if icons is not None and tray:  # if the icons cannot be read, show nothing over them
            t = W.RECT()
            GetWindowRect(tray, C.byref(t))
            area, picture = icons
            left, right = r.left + STRIP_LEFT, t.left - STRIP_PAD
            used = used_width(picture)
            if used:
                left = max(left, area.left + used + STRIP_PAD)
            image = panel.strip(readings, right - left)
        if image:
            paint(strip["hwnd"], image, (left, top))
            ShowWindow(strip["hwnd"], 4)
        else:
            ShowWindow(strip["hwnd"], 0)

    def tick():
        readings = panel.read()
        origin = portrait_origin()
        if origin:
            ShowWindow(hwnd, 4)
            paint(hwnd, panel.render(readings), origin)
        else:
            ShowWindow(hwnd, 0)
        tick_strip(readings)

    logging.info("Started")
    while True:
        # An Explorer restart takes the owned window with it; make a new one.
        if not (hwnd and IsWindow(hwnd)):
            if not FindWindow("Progman", None):
                time.sleep(2)
                continue
            hwnd = create()
            tick()
        if u32.PeekMessageW(C.byref(msg), None, 0, 0, 1):
            if msg.message == 0x113:  # WM_TIMER
                tick()
            u32.DispatchMessageW(C.byref(msg))
        else:
            u32.MsgWaitForMultipleObjects(0, None, False, INTERVAL_MS, 0x4FF)


if __name__ == "__main__":
    u32.SetProcessDpiAwarenessContext(C.c_void_p(-4))
    log = os.path.splitext(os.path.abspath(__file__))[0] + ".log"
    logging.basicConfig(format="%(asctime)s %(message)s", level=logging.INFO,
                        handlers=[logging.handlers.RotatingFileHandler(log, maxBytes=200_000, backupCount=1)])
    try:
        if sys.argv[1:2] == ["--png"]:
            p = Panel()
            p.render(p.read())
            time.sleep(2)
            p.render(p.read()).save(sys.argv[2])
        else:
            run()
    except Exception:
        logging.exception("Stopped on an error")
        raise
