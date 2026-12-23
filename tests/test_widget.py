"""Tests of resource-widget.c through the DLL that build.ps1 makes first. Standard library only. They read this
computer's hardware; the ones for NVIDIA cards are skipped without one."""
import ctypes as C
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import winreg
from ctypes import wintypes as W

DLL = os.path.join(tempfile.gettempdir(), "resource-widget-build", "resource-widget-test.dll")
native = C.WinDLL(DLL)
user32 = C.WinDLL("user32", use_last_error=True)
U64, GIB = C.c_ulonglong, 1024 ** 3
SCALES = (100, 125, 150, 175, 200, 300)
ALL_ROWS = "gpu vram cpu ram apps disk network"
HAS_NVIDIA = os.path.exists(os.path.join(os.environ["WINDIR"], "System32", "nvml.dll"))


class Readings(C.Structure):
    _fields_ = [("gpu_ok", C.c_int), ("util", C.c_int), ("temp", C.c_int), ("mw", C.c_int), ("vused", U64), ("vtotal", U64),
                ("cpu_ok", C.c_int), ("ram_ok", C.c_int), ("net_ok", C.c_int), ("load", C.c_double), ("ghz", C.c_double),
                ("rused", U64), ("rtotal", U64), ("down", C.c_double), ("up", C.c_double),
                ("disk_ok", C.c_int), ("dfree", U64), ("dtotal", U64), ("read", C.c_double), ("write", C.c_double)]


class StripView(C.Structure):
    _fields_ = [("width", C.c_int), ("value", C.c_wchar * 16 * 5), ("up", C.c_wchar * 16), ("meter", C.c_short * 5)]


class AppList(C.Structure):
    _fields_ = [("name", C.c_wchar * 48 * 4), ("bytes", U64 * 4), ("count", C.c_int)]


class CpuSample(C.Structure):
    _fields_ = [("perf", U64), ("util", U64), ("perf_base", C.c_uint32), ("util_base", C.c_uint32), ("mhz", C.c_uint32),
                ("at", C.c_double)]


class Adapter(C.Structure):
    _fields_ = [("luid", U64), ("rx", U64), ("tx", U64), ("up", C.c_int), ("known", C.c_int)]


class Settings(C.Structure):
    _fields_ = [(n, C.c_int) for n in ("panel", "strip", "monitor", "at_left", "at_bottom", "margin_x", "margin_y", "scale", "start")]


class WNDCLASSW(C.Structure):
    _fields_ = [("style", C.c_uint), ("lpfnWndProc", C.WINFUNCTYPE(C.c_ssize_t, C.c_void_p, C.c_uint, C.c_size_t, C.c_ssize_t)),
                ("cbClsExtra", C.c_int), ("cbWndExtra", C.c_int), ("hInstance", C.c_void_p), ("hIcon", C.c_void_p),
                ("hCursor", C.c_void_p), ("hbrBackground", C.c_void_p), ("lpszMenuName", C.c_wchar_p), ("lpszClassName", C.c_wchar_p)]


class Monitor(C.Structure):
    _fields_ = [("handle", C.c_void_p), ("r", W.RECT), ("main", C.c_int)]


class Monitors(C.Structure):
    _fields_ = [("list", Monitor * 16), ("count", C.c_int)]


def random_readings(rng):
    """Mostly plausible values with the extremes and missing sources mixed in."""
    def there():
        return rng.random() > 0.03
    speed = [rng.choice((0.0, 512.0, 1048575.0, 1048576.0, 10 ** rng.uniform(0, 9.4))) for _ in range(4)]
    return Readings(there(), rng.choice((0, 1, 100, rng.randint(0, 100))), rng.choice((-1, rng.randint(5, 105))),
                    rng.choice((-1, rng.randint(0, 600_000))), rng.randint(0, 16 * GIB), 16 * GIB, there(), there(), there(),
                    rng.choice((0.0, 100.0, 0.5, 2.5, rng.uniform(0, 100))), rng.uniform(0.4, 5.8),
                    rng.randint(1, 64 * GIB), 64 * GIB + 12345, speed[0], speed[1],
                    there(), rng.randint(0, 2000 * GIB), 2000 * GIB, speed[2], speed[3])


def px_at(length, scale):
    return (length * scale + 50) // 100


class Panel:
    """One picture, drawn by its own copy of the DLL if asked, so it has its own history."""
    def __init__(self, scale=100, rows=ALL_ROWS, dll=native):
        self.dll, self.apps, self.first, self.last = dll, AppList(), C.c_int(), C.c_int()
        dll.test_scale(scale)
        dll.plan_rows(rows)
        self.width, self.height = px_at(480, scale), dll.test_height()
        self.px = (C.c_uint32 * (self.width * self.height))()

    def draw(self, readings, everything=0):
        self.dll.draw_panel(C.byref(readings), C.byref(self.apps), self.px, everything, C.byref(self.first), C.byref(self.last))
        return bytes(self.px)


def text_width(font, text):
    native.text_width.argtypes = [C.c_void_p, C.c_wchar_p]
    return native.text_width(C.addressof(C.c_char.in_dll(native, font)), text)


class Drawing(unittest.TestCase):
    def setUp(self):
        native.test_scale(100)
        native.plan_rows(ALL_ROWS)

    def assert_valid(self, px):
        """In premultiplied colour no channel is above alpha."""
        for word in set(px):
            alpha = word >> 24
            self.assertTrue(all((word >> s & 255) <= alpha for s in (0, 8, 16)), hex(word))

    def test_redrawing_changed_rows_gives_the_whole_picture(self):
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
            one, twin = (C.WinDLL(shutil.copy(DLL, os.path.join(folder, name))) for name in ("one.dll", "twin.dll"))
            for scale in SCALES:
                rng = random.Random(scale)
                partly, whole = Panel(scale, dll=one), Panel(scale, dll=twin)
                for i in range(90):
                    if i % 20 > 3 or not i:  # some frames repeat, so rows are left alone
                        readings = random_readings(rng)
                    if i % 7 == 0:
                        for panel in (partly, whole):
                            panel.apps.count = 1
                            panel.apps.name[0].value, panel.apps.bytes[0] = f"App {i}", i * GIB
                    before = bytes(partly.px)
                    now = partly.draw(readings, i == 0)
                    self.assertTrue(now == whole.draw(readings, 1), f"scale {scale}, frame {i}")
                    stride = partly.width * 4  # only the reported rows are sent to the screen
                    self.assertTrue(before[:partly.first.value * stride] == now[:partly.first.value * stride])
                    if partly.last.value:
                        self.assertTrue(before[partly.last.value * stride:] == now[partly.last.value * stride:])
                self.assert_valid(partly.px)
            for dll in (one, twin):
                C.WinDLL("kernel32").FreeLibrary(C.c_void_p(dll._handle))

    def test_rows_can_be_chosen(self):
        for rows, ok, height in ((ALL_ROWS, 1, 776), ("cpu", 1, 132), ("CPU, ram", 1, 244), ("ram apps", 1, 216),
                                 ("cpu apps", 1, 132), ("cpu cpu", 1, 132), ("cpu fan", 0, 132), ("", 0, 20), ("apps", 0, 20)):
            self.assertEqual((bool(native.plan_rows(rows)), native.test_height()), (bool(ok), height), rows)
        one = Panel(rows="disk")
        one.draw(random_readings(random.Random(1)), 1)
        self.assertEqual((one.first.value, one.last.value), (0, 132))

    def test_disk_row(self):
        """The bar shows how full the drive is; only the disk row changes."""
        panel = Panel()
        before = panel.draw(Readings(), 1)
        after = panel.draw(Readings(disk_ok=1, dfree=500 * GIB, dtotal=2000 * GIB, read=5e6, write=1.5e9))
        self.assertEqual((panel.first.value, panel.last.value), (550, 646))
        self.assertEqual(after[:550 * 1920] + after[646 * 1920:], before[:550 * 1920] + before[646 * 1920:])
        bar = [panel.px[(550 + 93) * 480 + x] for x in range(24, 456)]
        self.assertAlmostEqual(bar.count(bar[10]) / len(bar), 0.75, delta=0.01)

    def test_strip_draws_inside_its_picture_at_any_width(self):
        rng = random.Random(2)
        for i in range(600):
            scale, view = rng.choice(SCALES), StripView()
            native.test_scale(scale)
            width, height = px_at(rng.randint(112, 1000), scale) + 1, px_at(34, scale)
            native.strip_view(C.byref(view), C.byref(random_readings(rng)), width)
            px = (C.c_uint32 * (width * height + 64))()
            px[width * height:] = [0xDEADBEEF] * 64
            native.draw_strip(C.byref(view), px)
            self.assertEqual(set(px[width * height:]), {0xDEADBEEF})
            self.assert_valid(px[:width * height])
            self.assertGreater(len(set(px[:width * height])), 10)

    def test_strip_says_unavailable_instead_of_zero(self):
        view = StripView()
        native.strip_view(C.byref(view), C.byref(Readings()), 500)
        self.assertEqual([v.value for v in view.value] + [view.up], ["–"] * 6)
        self.assertEqual(list(view.meter), [-1] * 5)

    def test_a_card_without_a_thermometer_shows_only_its_load(self):
        view = StripView()
        native.strip_view(C.byref(view), C.byref(Readings(gpu_ok=1, util=7, temp=-1, mw=-1, vused=GIB, vtotal=2 * GIB)), 500)
        self.assertEqual(view.value[0].value, "7%")

    def test_a_lot_of_memory_loses_its_decimal(self):
        for used, text in ((99.94, "99.9 G"), (99.96, "100 G"), (512, "512 G")):
            view = StripView()
            native.strip_view(C.byref(view), C.byref(Readings(ram_ok=1, rused=int(used * GIB), rtotal=1024 * GIB)), 500)
            self.assertEqual(view.value[3].value, text)

    def test_the_longest_values_fit_their_cells(self):
        cells = ((112, "GPU", "100%  99°"), (92, "VRAM", "99.9 G"), (80, "CPU", "100%"), (92, "RAM", "99.9 G"))
        for scale in SCALES:
            native.test_scale(scale)
            for width, name, value in cells:
                self.assertLess(text_width("key_font", name) + text_width("figure_font", value), px_at(width, scale), (scale, name))
            self.assertLess(text_width("net_font", "↓999.9 MB/s") + px_at(5, scale), px_at(88, scale))

    def test_strip_drops_least_important_readings_first(self):
        names, order = ("GPU", "VRAM", "CPU", "RAM", "NET"), ("NET", "VRAM", "RAM", "CPU", "GPU")
        widths = dict(zip(names, (112, 92, 80, 92, 88)))
        for scale in (100, 200):
            native.test_scale(scale)
            for room in range(-50, 700):
                keep = list(names)
                for name in order:
                    if sum(widths[n] + 16 for n in keep) - 16 <= room:
                        break
                    keep.remove(name)
                kept = native.fit(room * scale // 100)
                self.assertEqual([n for i, n in enumerate(names) if kept >> i & 1], keep, room)

    def test_strip_starts_after_icons_that_wrapped_to_the_lower_row(self):
        px = (C.c_uint32 * (776 * 81))()
        px[20 * 776 + 300] = 0xFFFFFFFF  # upper row only
        self.assertEqual(native.used_width(px, 776, 81), 0)
        px[79 * 776 + 199] = 0xFF000000  # a dark pixel in the lower row still counts
        self.assertEqual(native.used_width(px, 776, 81), 200)
        px[45 * 776 + 775] = 1
        self.assertEqual(native.used_width(px, 776, 81), 776)


class Placing(unittest.TestCase):
    def setUp(self):
        native.plan_rows(ALL_ROWS)

    def read(self, text):
        s = Settings()
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "resource-widget.ini")
            if text is not None:
                with open(path, "w", encoding="ascii") as f:
                    f.write(text)
            native.read_settings.argtypes = [C.c_void_p, C.c_wchar_p]
            native.read_settings(C.byref(s), path)
        native.test_scale(100)
        return tuple(getattr(s, n) for n, _ in s._fields_) + (native.test_height(),)

    def test_settings(self):
        default = (1, 1, 0, 0, 0, 50, 60, 0, -1, 776)
        self.assertEqual(self.read(None), default)
        self.assertEqual(self.read("[widget]\nmonitor=2\ncorner=Bottom-Left\nmargin_x=0\nmargin_y=5\nscale=150\nstrip=0\n"
                                   "rows=cpu ram\n"), (1, 0, 2, 1, 1, 0, 5, 150, -1, 244))
        self.assertEqual(self.read("[widget]\nmonitor=main\npanel=0\ncorner=bottom-right\nstart_with_windows=1"),
                         (0, 1, -1, 0, 1, 50, 60, 0, 1, 776))
        self.assertEqual(self.read("[widget]\nmonitor=-3\ncorner=middle\nmargin_x=-5\nmargin_y=99999\nscale=9\nrows=fan"), default)

    def test_the_example_file_holds_the_defaults(self):
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "resource-widget.example.ini")) as f:
            made, missing = self.read(f.read()), self.read(None)
        self.assertEqual(made[:8] + made[9:], missing[:8] + missing[9:])
        self.assertEqual((made[8], missing[8]), (0, -1))  # only a line in the file touches what starts with Windows

    def test_start_with_windows(self):
        name, native.start_entry.argtypes = "ResourceWidget.Test", [C.c_wchar_p, C.c_wchar_p, C.c_int]
        self.addCleanup(native.start_entry, name, "", 0)
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Microsoft\Windows\CurrentVersion\Run")
        self.addCleanup(key.Close)
        self.assertEqual(native.start_entry(name, r"C:\a folder\w.exe", -1), 0)
        self.assertEqual(native.start_entry(name, r"C:\a folder\w.exe", 1), 1)
        self.assertEqual(winreg.QueryValueEx(key, name), (r'"C:\a folder\w.exe"', winreg.REG_SZ))
        self.assertEqual(native.start_entry(name, r"C:\a folder\w.exe", 0), 0)

    def place(self, size, dpi, **settings):
        s, at = Settings(panel=1, strip=1, margin_x=50, margin_y=60), W.POINT()
        for name, value in settings.items():
            setattr(s, name, value)
        work = W.RECT(1000, -200, 1000 + size[0], -200 + size[1])
        percent = native.place_panel(C.byref(s), C.byref(work), dpi, C.byref(at))
        width, height = px_at(480, percent), px_at(776, percent)
        return percent, at.x - 1000, at.y + 200, size[0] - (at.x - 1000) - width, size[1] - (at.y + 200) - height

    def test_corners_and_scaling(self):
        self.assertEqual(self.place((1920, 1040), 96), (100, 1390, 60, 50, 204))
        self.assertEqual(self.place((3840, 2100), 192)[0:3:2], (200, 120))
        self.assertEqual(self.place((1920, 1040), 96, at_left=1, at_bottom=1)[1::3], (50, 60))
        self.assertEqual(self.place((3840, 2100), 192, scale=125)[0], 125)

    def test_it_always_fits_the_screen(self):
        for size in ((1366, 728), (1920, 1032), (1280, 680), (1080, 1880), (2560, 1400), (800, 560)):
            for dpi in (96, 120, 144, 192, 288):
                for corner in range(4):
                    placed = self.place(size, dpi, at_left=corner & 1, at_bottom=corner >> 1)
                    self.assertGreaterEqual(min(placed[1:]), 0, (size, dpi, placed))

    def test_which_monitor(self):
        wide, tall = W.RECT(0, 0, 1920, 1080), W.RECT(1920, 0, 3000, 1920)
        left = W.RECT(-1920, 0, 0, 1080)
        both = Monitors((Monitor * 16)(Monitor(1, left, 0), Monitor(2, wide, 1), Monitor(3, tall, 0)), 3)
        for wanted, found in ((0, 2), (-1, 1), (1, 0), (2, 1), (3, 2), (4, 1)):
            self.assertEqual(native.choose_monitor(C.byref(both), wanted), found, wanted)
        both.count = 2
        self.assertEqual(native.choose_monitor(C.byref(both), 0), 1)  # no portrait one: the main one


class Apps(unittest.TestCase):
    def snapshot(self, processes):
        """What NtQuerySystemInformation returns: (name, private bytes) per process, with threads in between."""
        data = C.create_string_buffer(sum(256 + 80 * (i % 3) for i in range(len(processes))))
        self.names, at = [], 0
        for i, (name, private) in enumerate(processes):
            size = 256 + 80 * (i % 3)
            text = C.create_unicode_buffer(name)
            self.names.append(text)
            struct.pack_into("<IIq", data, at, size if i + 1 < len(processes) else 0, i % 3, private)
            struct.pack_into("<HHIQ", data, at + 56, len(name) * 2, 0, 0, C.addressof(text) if name else 0)
            at += size
        return data

    def top(self, processes, size=None):
        data, out = self.snapshot(processes), AppList()
        ok = native.top_apps(data, len(data) if size is None else size, (C.c_ubyte * 24 * len(processes))(), C.byref(out))
        return ok, [(out.name[i].value, out.bytes[i]) for i in range(out.count)]

    def test_groups_sums_names_and_orders(self):
        ok, apps = self.top([("", 99 * GIB), ("System", 5), ("editor.exe", 300), ("browser.exe", 100), ("vmmemWSL", 500),
                             ("Browser.EXE", 150), ("Music (Beta).exe", 90), ("browser.exe", 100), ("python.exe", 80)])
        self.assertEqual((ok, apps), (1, [("WSL", 500), ("Browser", 350), ("Editor", 300), ("Music (Beta)", 90)]))

    def test_odd_names(self):
        self.assertEqual(self.top([(".exe", 4), ("exe", 3), ("á\u4e2d.exe", 2), ("x" * 60 + ".exe", 1)])[1],
                         [(".exe", 4), ("Exe", 3), ("??", 2), ("X" + "x" * 45 + "…", 1)])
        self.assertEqual(self.top([("a.exe", 7), ("b.exe", 0)])[1], [("A", 7)])

    def test_damaged_data_gives_no_list(self):
        for size in (0, 100, 255, 300):
            self.assertEqual(self.top([("a", 1), ("b", 2)], size)[0], 0, size)
        data = self.snapshot([("a", 1), ("b", 2)])
        struct.pack_into("<I", data, 0, 8)  # an entry shorter than its header
        self.assertEqual(native.top_apps(data, len(data), (C.c_ubyte * 48)(), C.byref(AppList())), 0)

    def test_live_list_grows_its_buffer(self):
        apps = AppList()
        size = C.c_uint32(4096)  # far too small at first
        self.assertEqual(native.read_apps(C.byref(apps), C.byref(size)), 1)
        self.assertGreater(size.value, 100_000)
        self.assertEqual(apps.count, 4)
        self.assertTrue(all(n.value and not n.value.lower().endswith(".exe") for n in apps.name))
        self.assertEqual(list(apps.bytes), sorted(apps.bytes, reverse=True))
        self.assertGreater(apps.bytes[3], 10 * 1024 ** 2)

    def test_list_is_drawn_between_ram_and_disk_only(self):
        """Long names stop short of the number; a list that failed leaves plain card."""
        for scale in (100, 150):
            panel, readings = Panel(scale), Readings()
            empty, stride = panel.draw(readings, 1), panel.width * 4
            top, bottom = px_at(18 + 3 * 112 + 100, scale), px_at(18 + 3 * 112 + 100, scale) + px_at(84, scale)
            panel.apps.count = 4
            for i in range(4):
                panel.apps.name[i].value, panel.apps.bytes[i] = "W" * 47, (100 + i) * GIB
            drawn = panel.draw(readings)
            self.assertEqual(drawn[:top * stride] + drawn[bottom * stride:], empty[:top * stride] + empty[bottom * stride:])
            value_left = px_at(456, scale) - text_width("detail_font", "103.0 GB")
            blank = panel.px[(top + 1) * panel.width + px_at(18, scale)]
            for y in range(top, bottom):
                for x in list(range(px_at(13, scale), px_at(24, scale))) + list(range(value_left - 12, value_left)):
                    self.assertEqual(panel.px[y * panel.width + x], blank, (x, y))
            panel.apps.count = 0
            self.assertEqual(panel.draw(readings), empty)


class Readers(unittest.TestCase):
    def rates(self, a, b):
        load, ghz = C.c_double(-1), C.c_double(-1)
        ok = native.cpu_rates(C.byref(a), C.byref(b), C.byref(load), C.byref(ghz))
        return ok, round(load.value, 6), round(ghz.value, 6)

    def test_cpu_base_counter_wrap(self):
        """The 32-bit base wraps every few minutes; PDH failed on it (0x800007d6) and the reading went stale."""
        a = CpuSample(10_000, 20_000, 2 ** 32 - 40, 2 ** 32 - 10, 4000)
        b = CpuSample(20_000, 25_000, 60, 90, 4000)
        self.assertEqual(self.rates(a, b), (1, 50.0, 4.0))

    def test_cpu_load_is_capped_and_bad_pairs_refused(self):
        a, b = CpuSample(0, 0, 0, 0, 4000), CpuSample(12_000, 13_000, 100, 100, 4000)
        self.assertEqual(self.rates(a, b), (1, 100.0, 4.8))
        self.assertEqual(self.rates(b, b)[0], 0)

    def test_net_ignores_new_and_reset_adapters(self):
        down, up = U64(), U64()
        for adapter, rx, tx in ((Adapter(1, 1000, 500, 1, 1), 3000, 1500), (Adapter(2, 9000, 9000, 1, 1), 10, 10),
                                (Adapter(3, 0, 0, 1, 0), 10 ** 9, 10 ** 9)):
            native.adapter_step(C.byref(adapter), U64(rx), U64(tx), C.byref(down), C.byref(up))
            self.assertEqual((adapter.rx, adapter.tx, adapter.known), (rx, tx, 1))
        self.assertEqual((down.value, up.value), (2000, 1000))

    def test_disk_rate(self):
        native.rate.restype, native.rate.argtypes = C.c_double, [U64, U64, C.c_double]
        self.assertEqual(native.rate(1000, 5000, 2.0), 2000)
        self.assertEqual(native.rate(5000, 1000, 2.0), 0)  # the counter started over
        self.assertEqual(native.rate(0, 5000, 0.0), 0)  # the first sample

    def test_live_disk(self):
        drive = os.environ["SystemDrive"] + "\\"
        native.test_read(C.byref(Readings()))
        with tempfile.TemporaryFile() as f:
            f.write(os.urandom(32 * 1024 ** 2))
            f.flush()
            os.fsync(f.fileno())
            r = Readings()
            native.test_read(C.byref(r))
        usage = shutil.disk_usage(drive)
        self.assertEqual((r.disk_ok, r.dtotal), (1, usage.total))
        self.assertAlmostEqual(r.dfree / GIB, usage.free / GIB, delta=2)
        self.assertGreater(r.write, 1024 ** 2)

    def read_twice(self, read):
        read(C.byref(Readings()))
        time.sleep(1)
        r = Readings()
        read(C.byref(r))
        return r

    def test_live_readings_are_plausible(self):
        r = self.read_twice(native.test_read)
        self.assertEqual((r.cpu_ok, r.ram_ok, r.net_ok), (1, 1, 1))
        self.assertTrue(0 <= r.load <= 100 and 0.1 < r.ghz < 8, (r.load, r.ghz))
        self.assertTrue(0 < r.rused < r.rtotal)
        self.assertTrue(r.down >= 0 and r.up >= 0)

    @unittest.skipUnless(HAS_NVIDIA, "needs an NVIDIA card")
    def test_both_gpu_sources_agree(self):
        """What other brands get is checked against NVIDIA's own numbers."""
        nvidia, windows = self.read_twice(native.read_nvidia), self.read_twice(native.read_any_gpu)
        self.assertEqual((nvidia.gpu_ok, windows.gpu_ok, windows.mw), (1, 1, -1))
        self.assertAlmostEqual(nvidia.vtotal / GIB, windows.vtotal / GIB, delta=0.5)
        self.assertAlmostEqual(nvidia.vused / GIB, windows.vused / GIB, delta=1.5)
        self.assertAlmostEqual(nvidia.temp, windows.temp, delta=5)
        self.assertTrue(0 <= windows.util <= 100)

    @unittest.skipUnless(HAS_NVIDIA, "needs an NVIDIA card")
    def test_nvidia_reader_starts_again_after_the_driver_dropped_it(self):
        """A failed read must end the NVML session: init is counted, so a second init alone changes nothing."""
        self.read_twice(native.read_nvidia)
        nvml = C.WinDLL("nvml.dll")
        handle = C.c_void_p()
        while nvml.nvmlDeviceGetHandleByIndex_v2(0, C.byref(handle)) == 0:  # as after a driver reset: every call now fails
            nvml.nvmlShutdown()
        r = Readings()
        native.test_read(C.byref(r))
        self.assertEqual((r.gpu_ok, r.mw), (1, -1))  # Windows' own numbers step in
        for _ in range(16):  # it waits a little before trying again
            r = Readings()
            native.test_read(C.byref(r))
        self.assertEqual(r.gpu_ok, 1)
        self.assertGreater(r.mw, 0)


class Windows(unittest.TestCase):
    """Real windows, none of them visible or active for more than a moment."""
    made = []  # keeps window classes and their callbacks alive until the windows are gone

    def window(self, ex=0, owner=None):
        user32.CreateWindowExW.restype = C.c_void_p
        user32.CreateWindowExW.argtypes = [C.c_ulong, C.c_wchar_p, C.c_wchar_p, C.c_ulong] + [C.c_int] * 4 + [C.c_void_p] * 4
        h = user32.CreateWindowExW(ex, "Static", "widget test", 0x80000000, 0, 0, 10, 10, owner, None, None, None)
        self.addCleanup(user32.DestroyWindow, C.c_void_p(h))
        return h

    def test_whatever_covers_the_taskbar_covers_the_strip(self):
        """The strip stayed above a fullscreen video, and later vanished under invisible overlays."""
        user32.FindWindowW.restype = user32.GetWindow.restype = C.c_void_p
        user32.GetWindow.argtypes = [C.c_void_p, C.c_uint]
        user32.SetWindowPos.argtypes = [C.c_void_p, C.c_void_p] + [C.c_int] * 4 + [C.c_uint]
        native.test_strip_on.argtypes, native.test_strip_on.restype = [C.c_void_p], C.c_int
        native.test_strip_window.restype = C.c_void_p
        keep = 0x13  # keep place and size, do not activate
        taskbar = self.window(ex=0x8)
        self.assertEqual(native.test_strip_on(taskbar), 1)
        strip = native.test_strip_window()

        def order():
            found, h = [], user32.GetWindow(taskbar, 0)  # from the top
            while h:
                if h in (taskbar, strip, video):
                    found.append({taskbar: "taskbar", strip: "strip", video: "video"}[h])
                h = user32.GetWindow(h, 2)
            return found

        video = self.window()
        native.stack_strip()
        self.assertEqual(order(), ["strip", "taskbar", "video"])
        # What Windows does under a fullscreen window: the taskbar goes behind it, the strip stays in front.
        user32.SetWindowPos(taskbar, video, 0, 0, 0, 0, keep | 0x200)
        native.stack_strip()
        self.assertEqual(order(), ["video", "strip", "taskbar"])
        user32.SetWindowPos(taskbar, -1, 0, 0, 0, 0, keep | 0x200)  # topmost again, now in front of the strip
        native.stack_strip()
        self.assertEqual(order(), ["strip", "taskbar", "video"])

    def test_a_vanished_explorer_does_not_end_the_widget(self):
        """The taskbar can go between finding it and creating the strip; that raised and stopped the widget."""
        dead = self.window()
        user32.DestroyWindow(C.c_void_p(dead))
        native.test_strip_on.argtypes = [C.c_void_p]
        self.assertEqual(native.test_strip_on(dead), 0)  # refused, returned, still here

    def taskbar(self, *path):
        """Windows nested like a taskbar's: (outermost, the one with the icons)."""
        proc_type = WNDCLASSW._fields_[1][1]
        user32.DefWindowProcW.argtypes, user32.DefWindowProcW.restype = [C.c_void_p, C.c_uint, C.c_size_t, C.c_ssize_t], C.c_ssize_t
        taskbar = parent = self.window()
        for name in path + ("MSTaskListWClass",):
            wc = WNDCLASSW(lpfnWndProc=proc_type(user32.DefWindowProcW), lpszClassName=name)
            self.made.append(wc)
            user32.RegisterClassW(C.byref(wc))
            parent = user32.CreateWindowExW(0, name, "", 0x40000000, 0, 0, 10, 10, parent, None, None, None)
            self.assertTrue(parent, name)
        return taskbar, parent

    def test_icon_window_on_both_kinds_of_taskbar(self):
        native.icon_window.argtypes, native.icon_window.restype = [C.c_void_p], C.c_void_p
        self.assertIsNone(native.icon_window(self.window()))
        for path in (("WorkerW",), ("ReBarWindow32", "MSTaskSwWClass")):
            taskbar, icons = self.taskbar(*path)
            self.assertEqual(native.icon_window(taskbar), icons)

    def test_a_frozen_taskbar_does_not_freeze_the_widget(self):
        """Explorer can hang for good; PrintWindow then never returned and the widget stopped with it."""
        code = """if 1:
            import ctypes as C, sys, time
            sys.path.insert(0, sys.argv[1])
            import test_widget as t
            w = t.Windows()
            print(w.taskbar("WorkerW")[0], flush=True)
            time.sleep(20)"""
        frozen = subprocess.Popen([sys.executable, "-B", "-c", code, os.path.dirname(os.path.abspath(__file__))],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(frozen.stdout.close)
        self.addCleanup(frozen.wait)
        self.addCleanup(frozen.kill)
        taskbar = int(frozen.stdout.readline())
        native.read_icons.argtypes = [C.c_void_p]
        start = time.monotonic()
        native.read_icons(taskbar)
        self.assertLess(time.monotonic() - start, 3)

    def test_failing_paint_leaks_nothing(self):
        native.test_surface_cycle.argtypes = [C.c_int]
        user32.GetGuiResources.argtypes = [C.c_void_p, C.c_ulong]
        me = C.c_void_p(-1)
        native.test_surface_cycle(5)
        before = user32.GetGuiResources(me, 0)
        native.test_surface_cycle(200)
        self.assertEqual(user32.GetGuiResources(me, 0), before)


if __name__ == "__main__":
    unittest.main()
