"""Tests of the native widget (resource-widget.c) through the DLL that build.ps1 makes first.
The drawing is compared pixel for pixel with the Python version it replaced, python_version.py."""
import ctypes as C
import importlib.util
import os
import random
import re
import shutil
import struct
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
DLL = os.path.join(tempfile.gettempdir(), "resource-widget-build", "resource-widget-test.dll")
spec = importlib.util.spec_from_file_location(
    "old", os.path.join(HERE, "python_version.py"))
old = importlib.util.module_from_spec(spec)
spec.loader.exec_module(old)
native = C.WinDLL(DLL)
user32 = C.WinDLL("user32", use_last_error=True)
U64, GIB = C.c_ulonglong, 1024 ** 3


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


def to_native(gpu, cpu, ram, net):
    r = Readings()
    if gpu:
        r.gpu_ok, r.util, r.temp, r.mw, r.vused, r.vtotal = 1, gpu[0], gpu[1], round(gpu[2] * 1000), gpu[3], gpu[4]
    if cpu:
        r.cpu_ok, r.load, r.ghz = 1, *cpu
    if ram:
        r.ram_ok, r.rused, r.rtotal = 1, *ram
    if net:
        r.net_ok, r.down, r.up = 1, *net
    return r


def premultiplied(image):
    return image.convert("RGBa").tobytes("raw", "BGRa")


def random_readings(rng):
    """Mostly plausible values with the extremes and missing sources mixed in."""
    gpu = (rng.choice((0, 1, 100, rng.randint(0, 100))), rng.randint(5, 105), rng.randint(0, 450_000) / 1000,
           rng.randint(0, 16 * GIB), 16 * GIB)
    cpu = (rng.choice((0.0, 100.0, 0.5, 2.5, rng.uniform(0, 100))), rng.uniform(0.4, 5.8))
    ram = (rng.randint(1, 64 * GIB), 64 * GIB + 12345)
    net = tuple(rng.choice((0.0, 512.0, 1048575.0, 1048576.0, 10 ** rng.uniform(0, 8.4))) for _ in range(2))
    return tuple(None if rng.random() < 0.03 else x for x in (gpu, cpu, ram, net))


class Drawing(unittest.TestCase):
    def test_panel_is_the_same_picture_as_before(self):
        rng = random.Random(1)
        reference, px, apps = old.Panel(), (C.c_uint32 * (480 * 776))(), AppList()
        first, last = C.c_int(), C.c_int()
        for i in range(400):
            if i % 50 > 5 or not i:  # some frames repeat, so rows are left alone
                readings = random_readings(rng)
            before = bytes(px)
            native.draw_panel(C.byref(to_native(*readings)), C.byref(apps), px, i % 97 == 0, C.byref(first), C.byref(last))
            now = bytes(px)
            stride = 480 * 4
            card = premultiplied(reference.render(readings))
            gap, disk = 454 * stride, slice(538 * stride, 650 * stride)
            # New since then, between RAM and Network: the (here empty) list of apps and the disk row.
            card = card[:gap] + card[gap:gap + stride] * 84 + now[disk] + card[gap:]
            self.assertEqual(now, card, f"frame {i} {readings}")
            # Only the reported rows are sent to the screen.
            self.assertEqual(before[:first.value * stride], now[:first.value * stride])
            if last.value:
                self.assertEqual(before[last.value * stride:], now[last.value * stride:])

    def test_disk_row(self):
        """The bar shows how full the drive is; only the disk row changes."""
        first, last, apps, px = C.c_int(), C.c_int(), AppList(), (C.c_uint32 * (480 * 776))()
        native.draw_panel(C.byref(Readings()), C.byref(apps), px, 1, C.byref(first), C.byref(last))
        before = bytes(px)
        r = Readings(disk_ok=1, dfree=500 * GIB, dtotal=2000 * GIB, read=5e6, write=1.5e9)
        native.draw_panel(C.byref(r), C.byref(apps), px, 0, C.byref(first), C.byref(last))
        self.assertEqual((first.value, last.value), (550, 646))
        after = bytes(px)
        self.assertEqual(after[:550 * 1920] + after[646 * 1920:], before[:550 * 1920] + before[646 * 1920:])
        bar = [px[(550 + 93) * 480 + x] for x in range(24, 456)]
        self.assertAlmostEqual(bar.count(bar[10]) / len(bar), 0.75, delta=0.01)

    def test_strip_is_the_same_picture_as_before(self):
        rng = random.Random(2)
        reference, view = old.Panel(), StripView()
        for i in range(600):
            readings, width = random_readings(rng), rng.randint(112, 1000)
            native.strip_view(C.byref(view), C.byref(to_native(*readings)), width)
            px = (C.c_uint32 * (width * 34))()
            native.draw_strip(C.byref(view), px)
            self.assertEqual(bytes(px), premultiplied(reference.strip(readings, width)), f"{width} {readings}")

    def test_strip_says_unavailable_instead_of_zero(self):
        view = StripView()
        native.strip_view(C.byref(view), C.byref(Readings()), 500)
        self.assertEqual([v.value for v in view.value] + [view.up], ["–"] * 6)
        self.assertEqual(list(view.meter), [-1] * 5)

    def test_strip_drops_least_important_readings_first(self):
        names = ("GPU", "VRAM", "CPU", "RAM", "NET")
        items = [(n, "", None) for n in names]
        for room in range(-50, 700):
            kept = native.fit(room)
            self.assertEqual([n for i, n in enumerate(names) if kept >> i & 1],
                             [i[0] for i in old.fit(items, old.CELLS, room)], room)

    def test_strip_starts_after_icons_that_wrapped_to_the_lower_row(self):
        px = (C.c_uint32 * (776 * 81))()
        px[20 * 776 + 300] = 0xFFFFFFFF  # upper row only
        self.assertEqual(native.used_width(px, 776, 81), 0)
        px[79 * 776 + 199] = 0xFF000000  # a dark pixel in the lower row still counts
        self.assertEqual(native.used_width(px, 776, 81), 200)
        px[45 * 776 + 775] = 1
        self.assertEqual(native.used_width(px, 776, 81), 776)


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

    def test_list_is_drawn_between_ram_and_network_only(self):
        """Long names stop short of the number; a list that failed leaves plain card."""
        first, last, readings = C.c_int(), C.c_int(), Readings()  # no readings: the graphs keep their history
        apps, px = AppList(), (C.c_uint32 * (480 * 776))()
        native.draw_panel(C.byref(readings), C.byref(apps), px, 1, C.byref(first), C.byref(last))
        empty = bytes(px)
        apps.count = 4
        for i in range(4):
            apps.name[i].value, apps.bytes[i] = "W" * 47, (100 + i) * GIB
        native.draw_panel(C.byref(readings), C.byref(apps), px, 0, C.byref(first), C.byref(last))
        drawn = bytes(px)
        self.assertEqual(drawn[:454 * 1920] + drawn[538 * 1920:], empty[:454 * 1920] + empty[538 * 1920:])
        value_left = 456 - native_width("103.0 GB")
        blank = empty[455 * 1920:455 * 1920 + 4 * 480][4 * 200:4 * 201]
        for y in range(454, 538):
            for x in list(range(13, 24)) + list(range(value_left - 14, value_left)) + list(range(457, 467)):
                self.assertEqual(drawn[(y * 480 + x) * 4:(y * 480 + x) * 4 + 4], blank, (x, y))
        apps.count = 0
        native.draw_panel(C.byref(readings), C.byref(apps), px, 0, C.byref(first), C.byref(last))
        self.assertEqual(bytes(px)[454 * 1920:538 * 1920], empty[454 * 1920:538 * 1920])


def native_width(text):
    return int(old.ui_font(14, "Regular Small").getlength(text))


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

    def test_live_readings_match_the_old_ones(self):
        gpu, cpu, net = old.Gpu(), old.Cpu(), old.Net()
        r = Readings()
        native.test_read(C.byref(r))
        time.sleep(1)
        r = Readings()
        g = gpu.read()
        native.test_read(C.byref(r))
        load, ghz = cpu.read()
        used, total = old.read_ram()
        net.read()
        self.assertEqual((r.gpu_ok, r.cpu_ok, r.ram_ok, r.net_ok), (1, 1, 1, 1))
        self.assertEqual((r.vtotal, r.rtotal), (g[4], total))
        self.assertAlmostEqual(r.vused / GIB, g[3] / GIB, delta=0.5)
        self.assertAlmostEqual(r.rused / GIB, used / GIB, delta=1)
        self.assertAlmostEqual(r.temp, g[1], delta=3)
        self.assertAlmostEqual(r.load, load, delta=15)
        self.assertAlmostEqual(r.ghz, ghz, delta=0.4)

    def test_gpu_reader_starts_again_after_the_driver_dropped_it(self):
        """A failed read must end the NVML session: init is counted, so a second init alone changes nothing."""
        r = Readings()
        native.test_read(C.byref(r))
        nvml = C.WinDLL("nvml.dll")
        handle = C.c_void_p()
        while nvml.nvmlDeviceGetHandleByIndex_v2(0, C.byref(handle)) == 0:  # as after a driver reset: every call now fails
            nvml.nvmlShutdown()
        r = Readings()
        native.test_read(C.byref(r))
        self.assertEqual(r.gpu_ok, 0)
        for _ in range(16):  # it waits a little before trying again
            r = Readings()
            native.test_read(C.byref(r))
        self.assertEqual(r.gpu_ok, 1)


class Windows(unittest.TestCase):
    """Real windows, none of them visible or active for more than a moment."""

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

    def test_failing_paint_leaks_nothing(self):
        native.test_surface_cycle.argtypes = [C.c_int]
        user32.GetGuiResources.argtypes = [C.c_void_p, C.c_ulong]
        me = C.c_void_p(-1)
        native.test_surface_cycle(5)
        before = user32.GetGuiResources(me, 0)
        native.test_surface_cycle(200)
        self.assertEqual(user32.GetGuiResources(me, 0), before)


class Source(unittest.TestCase):
    def test_generated_data_is_up_to_date(self):
        gen_spec = importlib.util.spec_from_file_location("gen", os.path.join(HERE, "..", "src", "gen.py"))
        gen = importlib.util.module_from_spec(gen_spec)
        gen_spec.loader.exec_module(gen)
        with open(os.path.join(HERE, "..", "src", "resource-widget-data.h"), encoding="ascii") as f:
            self.assertIn(gen.card(), re.sub(r"\r", "", f.read()))


if __name__ == "__main__":
    unittest.main()
