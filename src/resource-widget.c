/* Resource readout on the portrait monitor, click-through: a panel on the wallpaper behind all
   windows, and one line in the empty lower half of that monitor's taskbar. One thread, a refresh
   every 2 seconds, no C runtime. Build and test: build.ps1. */
#include <winsock2.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <perflib.h>
#include <imm.h>
#include <emmintrin.h>
#include <winternl.h>
#include <winioctl.h>

typedef struct { WCHAR c; UINT16 bits; signed char advance, x, y; BYTE w, h; } Glyph;
#include "resource-widget-data.h"

enum { INTERVAL_MS = 2000, WIDTH = 480, HEIGHT = 776, ROW = 112, ROWS = 5, PANEL_ROWS = 6, LEFT = 24, RIGHT = WIDTH - 24,
       APPS = 4, APP_LINE = 20, APPS_TOP = 18 + 3 * 112 + 100, APPS_HEIGHT = APPS * APP_LINE + 4,  /* the list under RAM */
       MARGIN_RIGHT = 50, MARGIN_TOP = 60, HISTORY = 70,  /* samples per graph, a bit over two minutes */
       /* Taskbar strip: STRIP_LEFT clears Start; the tray edge and icons wrapped to the lower row are read live. */
       STRIP_LEFT = 56, STRIP_HEIGHT = 34, TWO_ROW_TASKBAR = 70, STRIP_PAD = 8, MIN_GAP = 16, MAX_GAP = 30,
       RECHECK_TICKS = 5, REPAINT_TICKS = 32, GPU_RETRY_TICKS = 15, TRIM_TICK = 3, MAX_ADAPTERS = 32,
       SETTLE_MS = 1000, SETTLE_STEP_MS = 50 };  /* the taskbar moves 50 to 200 ms after the shell says so */
enum { GPU, VRAM, CPU, RAM, NET_ROW, DISK_ROW };  /* the strip has the first ROWS, the panel all */
#define GB_SHIFT 30

typedef struct {
    int gpu_ok, util, temp, milliwatts;
    UINT64 vram_used, vram_total;
    int cpu_ok, ram_ok, net_ok;
    double load, ghz;
    UINT64 ram_used, ram_total;
    double down, up;  /* bytes per second */
    int disk_ok;
    UINT64 disk_free, disk_total;
    double read, write;  /* bytes per second */
} Readings;

#ifdef TEST
#define API __declspec(dllexport)
#else
#define API static
#pragma function(memset, memcpy, memcmp)
int _fltused;
void *memset(void *to, int value, size_t n) { __stosb(to, (BYTE)value, n); return to; }
void *memcpy(void *to, const void *from, size_t n) { __movsb(to, from, n); return to; }
int memcmp(const void *a, const void *b, size_t n) {
    for (const BYTE *p = a, *q = b; n--; p++, q++) if (*p != *q) return *p - *q;
    return 0;
}
#endif

/* ---------------------------------------------------------------- log */

enum { F_GPU = 1, F_CPU = 2, F_RAM = 4, F_NET = 8, F_TASKBAR = 16, F_WINDOW = 32, F_PAINT = 64, F_APPS = 128, F_DISK = 256 };
static unsigned failed;
static WCHAR log_path[MAX_PATH + 8];

static void log_line(const char *text, long code) {
    if (!log_path[0]) return;
    WCHAR old[MAX_PATH + 16];
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (GetFileAttributesExW(log_path, GetFileExInfoStandard, &info) && info.nFileSizeLow > 200000) {
        wsprintfW(old, L"%s.1", log_path);
        MoveFileExW(log_path, old, MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE f = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    char line[256];
    SYSTEMTIME t;
    DWORD written;
    GetLocalTime(&t);
    int n = wsprintfA(line, "%04d-%02d-%02d %02d:%02d:%02d,%03d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                      t.wSecond, t.wMilliseconds);
    n += wsprintfA(line + n, code ? "%s: error %ld (0x%lx)\r\n" : "%s\r\n", text, code, code);
    WriteFile(f, line, n, &written, NULL);
    CloseHandle(f);
}

/* One log line when something starts failing, none while it stays that way. Returns ok. */
static int check(unsigned what, int ok, const char *text, long code) {
    if (ok) failed &= ~what;
    else if (!(failed & what)) { failed |= what; log_line(text, code ? code : -1); }
    return ok;
}

/* ---------------------------------------------------------------- readings */

/* Half to even, like Python's formatting. */
static int round_even(double v) { return _mm_cvtsd_si32(_mm_set_sd(v)); }

static double seconds(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)frequency.QuadPart;
}

static struct {
    HMODULE dll;
    int retry;
    int (*init)(void), (*shutdown)(void), (*handle)(unsigned, void **), (*util)(void *, unsigned *),
        (*temp)(void *, int, unsigned *), (*power)(void *, unsigned *), (*memory)(void *, UINT64 *);
} nv;

static int gpu_open(void) {
    if (!(nv.dll = LoadLibraryExW(L"nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32))) return -(int)GetLastError();
    *(FARPROC *)&nv.init = GetProcAddress(nv.dll, "nvmlInit_v2");
    *(FARPROC *)&nv.shutdown = GetProcAddress(nv.dll, "nvmlShutdown");
    *(FARPROC *)&nv.handle = GetProcAddress(nv.dll, "nvmlDeviceGetHandleByIndex_v2");
    *(FARPROC *)&nv.util = GetProcAddress(nv.dll, "nvmlDeviceGetUtilizationRates");
    *(FARPROC *)&nv.temp = GetProcAddress(nv.dll, "nvmlDeviceGetTemperature");
    *(FARPROC *)&nv.power = GetProcAddress(nv.dll, "nvmlDeviceGetPowerUsage");
    *(FARPROC *)&nv.memory = GetProcAddress(nv.dll, "nvmlDeviceGetMemoryInfo");
    int rc = nv.init && nv.shutdown && nv.handle && nv.util && nv.temp && nv.power && nv.memory
             ? nv.init() : -ERROR_PROC_NOT_FOUND;
    if (rc) { FreeLibrary(nv.dll); nv.dll = NULL; }
    return rc;
}

static void read_gpu(Readings *r) {
    if (nv.retry > 0) { nv.retry--; return; }
    void *h;
    unsigned util[2], temp, power;
    UINT64 mem[3];  /* total, free, used */
    int rc = nv.dll ? 0 : gpu_open();
    if (!rc) {
        /* Fetch the handle each time: it goes stale after a driver reset or update. */
        (rc = nv.handle(0, &h)) || (rc = nv.util(h, util)) || (rc = nv.temp(h, 0, &temp))
            || (rc = nv.power(h, &power)) || (rc = nv.memory(h, mem));
        /* Init is counted: without the shutdown, a new init does nothing and a reset driver never comes back. */
        if (rc) { nv.shutdown(); FreeLibrary(nv.dll); nv.dll = NULL; }
    }
    if (!check(F_GPU, !rc, "Reading gpu failed", rc)) { nv.retry = GPU_RETRY_TICKS; return; }
    r->gpu_ok = 1; r->util = util[0]; r->temp = temp; r->milliwatts = power; r->vram_used = mem[2]; r->vram_total = mem[0];
}

/* "Processor Information", _Total: the counters Task Manager uses, asked for directly instead of
   through PDH, which costs about 1 ms and 3.5 MB more for the same numbers. */
static const GUID PROCESSOR_INFORMATION = {0xb4fc721a, 0x0378, 0x476f, {0x89, 0xba, 0xa5, 0xa7, 0x9f, 0x81, 0x0b, 0x36}};
enum { FREQUENCY = 17, PERFORMANCE = 24, PERFORMANCE_BASE = 25, UTILITY = 26, UTILITY_BASE = 27 };
typedef struct { UINT64 perf, util; UINT32 perf_base, util_base, mhz; double at; } CpuSample;
static struct { HANDLE query; CpuSample last; double load, ghz; } cpu;

/* The bases are 32-bit and wrap every few minutes; unsigned subtraction carries straight on. */
API int cpu_rates(const CpuSample *a, const CpuSample *b, double *load, double *ghz) {
    UINT32 perf_base = b->perf_base - a->perf_base, util_base = b->util_base - a->util_base;
    if (!perf_base || !util_base || b->perf < a->perf || b->util < a->util) return 0;
    *load = min((double)(b->util - a->util) / util_base, 100);
    *ghz = (double)b->mhz * ((double)(b->perf - a->perf) / perf_base) / 100 / 1000;
    return 1;
}

static long cpu_sample(CpuSample *s) {
    static union { PERF_DATA_HEADER header; BYTE bytes[2048]; } data;
    ULONG size, rc;
    if (!cpu.query) {
        struct { PERF_COUNTER_IDENTIFIER id; WCHAR name[8]; } total = {{PROCESSOR_INFORMATION}, L"_Total"};
        total.id.Size = sizeof total;
        total.id.CounterId = PERF_WILDCARD_COUNTER;
        total.id.InstanceId = 0xFFFFFFFF;
        if ((rc = PerfOpenQueryHandle(NULL, &cpu.query))) { cpu.query = NULL; return rc; }
        if ((rc = PerfAddCounters(cpu.query, &total.id, sizeof total)) || (rc = total.id.Status)) return rc;
    }
    if ((rc = PerfQueryCounterData(cpu.query, &data.header, sizeof data, &size))) return rc;
    PERF_COUNTER_HEADER *h = (void *)(&data.header + 1);
    if (data.header.dwNumCounters != 1 || h->dwType != PERF_MULTIPLE_COUNTERS) return ERROR_INVALID_DATA;
    PERF_MULTI_COUNTERS *ids = (void *)(h + 1);
    ULONG *id = (void *)(ids + 1);
    BYTE *p = (BYTE *)ids + ids->dwSize, *end = data.bytes + size;
    int found = 0;
    for (ULONG i = 0; i < ids->dwCounters && p < end; i++) {
        PERF_COUNTER_DATA *d = (void *)p;
        void *v = d + 1;
        switch (id[i]) {
        case FREQUENCY: s->mhz = *(UINT32 *)v; found++; break;
        case PERFORMANCE: s->perf = *(UINT64 *)v; found++; break;
        case PERFORMANCE_BASE: s->perf_base = *(UINT32 *)v; found++; break;
        case UTILITY: s->util = *(UINT64 *)v; found++; break;
        case UTILITY_BASE: s->util_base = *(UINT32 *)v; found++; break;
        }
        p += d->dwSize;
    }
    s->at = seconds();
    return found == 5 ? 0 : ERROR_INVALID_DATA;
}

static void read_cpu(Readings *r) {
    CpuSample now;
    long rc = cpu_sample(&now);
    if (!check(F_CPU, !rc, "Reading cpu failed", rc)) {
        if (cpu.query) PerfCloseQueryHandle(cpu.query);
        cpu.query = NULL;
        cpu.last.at = 0;
        return;
    }
    /* Over a long gap (sleep) a base may have wrapped more than once: keep the last values for one round. */
    if (cpu.last.at && now.at - cpu.last.at < 60) cpu_rates(&cpu.last, &now, &cpu.load, &cpu.ghz);
    cpu.last = now;
    r->cpu_ok = cpu.ghz > 0;
    r->load = cpu.load;
    r->ghz = cpu.ghz;
}

static void read_ram(Readings *r) {
    MEMORYSTATUSEX m = {sizeof m};
    if (!check(F_RAM, GlobalMemoryStatusEx(&m), "Reading ram failed", GetLastError())) return;
    r->ram_ok = 1; r->ram_used = m.ullTotalPhys - m.ullAvailPhys; r->ram_total = m.ullTotalPhys;
}

/* Bytes per second on physical adapters only, so VPN traffic is not counted twice. */
typedef struct { UINT64 luid, in, out; int up, known; } Adapter;
static struct { Adapter list[MAX_ADAPTERS]; int count, age; double at; HANDLE notify; } net;
static volatile LONG net_changed;

/* Windows calls this on its own thread when an adapter comes, goes, connects or disconnects. */
static void NETIOAPI_API_ on_net_change(void *context, MIB_IPINTERFACE_ROW *row, MIB_NOTIFICATION_TYPE type) {
    InterlockedExchange(&net_changed, 1);
}

/* The table of all interfaces with statistics can take 80 ms and more, so it is read without them to find the physical adapters, and counters are asked for one adapter at a time. */
static long net_find(void) {
    MIB_IF_TABLE2 *table;
    long rc = GetIfTable2Ex(MibIfTableNormalWithoutStatistics, &table);
    if (rc) return rc;
    static Adapter found[MAX_ADAPTERS];
    int n = 0;
    for (ULONG i = 0; i < table->NumEntries && n < MAX_ADAPTERS; i++) {
        MIB_IF_ROW2 *row = &table->Table[i];
        /* A filter interface repeats the counters of the adapter below it. */
        if (!row->InterfaceAndOperStatusFlags.HardwareInterface || row->InterfaceAndOperStatusFlags.FilterInterface) continue;
        Adapter a = {row->InterfaceLuid.Value};
        for (int k = 0; k < net.count; k++) if (net.list[k].luid == a.luid) a = net.list[k];
        a.up = row->OperStatus == IfOperStatusUp;
        if (!a.up) a.known = 0;
        found[n++] = a;
    }
    FreeMibTable(table);
    memcpy(net.list, found, sizeof found);
    net.count = n;
    return 0;
}

/* Adds what an adapter moved since its last sample; one that just appeared or reset adds nothing. */
API void adapter_step(Adapter *a, UINT64 in, UINT64 out, UINT64 *down, UINT64 *up) {
    if (a->known && in > a->in) *down += in - a->in;
    if (a->known && out > a->out) *up += out - a->out;
    a->in = in; a->out = out; a->known = 1;
}

static void read_net(Readings *r) {
    if (!net.notify) NotifyIpInterfaceChange(AF_UNSPEC, on_net_change, NULL, FALSE, &net.notify);
    if (InterlockedExchange(&net_changed, 0) || net.age-- <= 0) {
        long rc = net_find();
        if (!check(F_NET, !rc, "Reading net failed", rc)) { net.age = 0; return; }
        net.age = net.notify ? REPAINT_TICKS : RECHECK_TICKS;
    }
    static MIB_IF_ROW2 row;
    UINT64 down = 0, up = 0;
    for (int i = 0; i < net.count; i++) {
        if (!net.list[i].up) continue;
        memset(&row, 0, sizeof row);
        row.InterfaceLuid.Value = net.list[i].luid;
        if (GetIfEntry2(&row)) { net.list[i].known = 0; net.age = 0; continue; }  /* unplugged: look again */
        adapter_step(&net.list[i], row.InOctets, row.OutOctets, &down, &up);
    }
    double now = seconds(), passed = now - net.at;
    r->net_ok = 1;
    if (net.at && passed > 0) { r->down = down / passed; r->up = up / passed; }
    net.at = now;
}

/* The drive Windows is on. The counters come from the volume itself (0.03 ms, no admin rights: the handle asks for no access). */
static struct { HANDLE volume; WCHAR root[4]; UINT64 in, out, free, total; double at; int age; } disk;

/* Bytes per second between two samples of a counter; 0 at first and when it went back. */
API double rate(UINT64 before, UINT64 now, double passed) {
    return passed > 0 && now > before ? (double)(now - before) / passed : 0;
}

static long disk_open(void) {
    WCHAR windows[MAX_PATH], path[] = L"\\\\.\\C:";
    if (!GetSystemWindowsDirectoryW(windows, MAX_PATH)) return GetLastError();
    path[4] = windows[0];
    lstrcpyW(disk.root, L"C:\\");
    disk.root[0] = windows[0];
    disk.volume = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (disk.volume != INVALID_HANDLE_VALUE) return 0;
    disk.volume = NULL;
    return GetLastError();
}

static void read_disk(Readings *r) {
    DISK_PERFORMANCE p;
    DWORD size;
    long rc = disk.volume ? 0 : disk_open();
    if (!rc && !DeviceIoControl(disk.volume, IOCTL_DISK_PERFORMANCE, NULL, 0, &p, sizeof p, &size, NULL)) rc = GetLastError();
    if (!rc && disk.age-- <= 0) {
        ULARGE_INTEGER total, left;
        if (GetDiskFreeSpaceExW(disk.root, NULL, &total, &left)) {
            disk.total = total.QuadPart;
            disk.free = left.QuadPart;
            disk.age = RECHECK_TICKS - 1;
        } else {
            rc = GetLastError();
        }
    }
    if (!check(F_DISK, !rc, "Reading disk failed", rc)) {
        if (disk.volume) CloseHandle(disk.volume);
        memset(&disk, 0, sizeof disk);
        return;
    }
    double now = seconds(), passed = disk.at ? now - disk.at : 0;
    r->disk_ok = 1; r->disk_free = disk.free; r->disk_total = disk.total;
    r->read = rate(disk.in, p.BytesRead.QuadPart, passed);
    r->write = rate(disk.out, p.BytesWritten.QuadPart, passed);
    disk.in = p.BytesRead.QuadPart;
    disk.out = p.BytesWritten.QuadPart;
    disk.at = now;
}

/* The apps using the most memory: private working set, added up over processes of the same name. */
typedef struct { WCHAR name[APPS][48]; UINT64 bytes[APPS]; int count; } AppList;
typedef struct { const WCHAR *name; UINT64 bytes; UINT32 length; } AppGroup;
#define LENGTH_MISMATCH ((long)0xC0000004)
enum { NEXT = 0, PRIVATE_BYTES = 8, NAME_LENGTH = 56, NAME = 64, PROCESS_SIZE = 256 };  /* SYSTEM_PROCESS_INFORMATION, x64 */

static WCHAR lower(WCHAR c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int same_name(const WCHAR *a, const WCHAR *b, UINT32 n) {
    while (n && lower(*a) == lower(*b)) a++, b++, n--;
    return !n;
}

/* "editor.exe" -> "Editor". to holds 48; a longer name is cut, and cut again to fit when drawn. */
static void friendly_name(WCHAR *to, const WCHAR *name, UINT32 n) {
    if (n > 4 && same_name(name + n - 4, L".exe", 4)) n -= 4;
    if (n == 8 && same_name(name, L"vmmemWSL", 8)) { lstrcpyW(to, L"WSL"); return; }
    int cut = n > 47;
    if (cut) n = 46;
    for (UINT32 i = 0; i < n; i++) to[i] = name[i] < 32 || name[i] > 126 ? L'?' : name[i];  /* no other glyphs baked in */
    if (to[0] >= 'a' && to[0] <= 'z') to[0] -= 32;
    if (cut) to[n++] = 0x2026;
    to[n] = 0;
}

/* groups needs room for size / PROCESS_SIZE entries. Returns 0 if the data makes no sense. */
API int top_apps(const BYTE *data, UINT32 size, AppGroup *groups, AppList *list) {
    UINT32 count = 0, next = 0;
    memset(list, 0, sizeof *list);
    for (UINT32 at = 0; ; at += next) {
        if (size < PROCESS_SIZE || at > size - PROCESS_SIZE) return 0;
        const BYTE *p = data + at;
        const WCHAR *name = *(const WCHAR **)(p + NAME);
        UINT32 n = *(UINT16 *)(p + NAME_LENGTH) / 2, i = 0;
        if (name && n) {  /* Idle has no name */
            while (i < count && !(groups[i].length == n && same_name(groups[i].name, name, n))) i++;
            if (i == count) { groups[count].name = name; groups[count].length = n; groups[count++].bytes = 0; }
            groups[i].bytes += *(UINT64 *)(p + PRIVATE_BYTES);
        }
        next = *(UINT32 *)(p + NEXT);
        if (!next) break;
        if (next < PROCESS_SIZE || next > size - at) return 0;
    }
    for (; list->count < APPS && (UINT32)list->count < count; list->count++) {
        AppGroup *top = groups;
        for (UINT32 i = 1; i < count; i++) if (groups[i].bytes > top->bytes) top = groups + i;
        if (!top->bytes) break;
        friendly_name(list->name[list->count], top->name, top->length);
        list->bytes[list->count] = top->bytes;
        top->bytes = 0;
    }
    return list->count > 0;
}

/* Takes several milliseconds with hundreds of processes, so it runs every RECHECK_TICKS and gives the memory back
   each time. size is remembered, so a machine with more processes does not fail first every time. */
API int read_apps(AppList *list, UINT32 *size) {
    long rc = LENGTH_MISMATCH;
    list->count = 0;
    for (int tries = 0; rc == LENGTH_MISMATCH && tries < 6; tries++) {
        ULONG used = 0;
        BYTE *data = VirtualAlloc(NULL, *size + *size / PROCESS_SIZE * sizeof(AppGroup), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!data) { rc = ERROR_NOT_ENOUGH_MEMORY; break; }
        rc = NtQuerySystemInformation(SystemProcessInformation, data, *size, &used);
        if (!rc && !top_apps(data, used, (AppGroup *)(data + *size), list)) { list->count = 0; rc = ERROR_INVALID_DATA; }
        VirtualFree(data, 0, MEM_RELEASE);
        if (rc == LENGTH_MISMATCH) *size = (max(used, *size) + 0x20000) & ~0xFFFu;  /* more may start in between */
    }
    return check(F_APPS, !rc, "Reading apps failed", rc);
}

/* ---------------------------------------------------------------- text */

typedef struct { BYTE first, count; } Font;  /* U+E000 is "RA" as one glyph */

static WCHAR *put(WCHAR *to, const WCHAR *text) { while (*text) *to++ = *text++; *to = 0; return to; }

static WCHAR *put_int(WCHAR *to, unsigned v) {
    WCHAR digits[12];
    int n = 0;
    do digits[n++] = L'0' + v % 10; while (v /= 10);
    while (n) *to++ = digits[--n];
    *to = 0;
    return to;
}

static WCHAR *put_tenths(WCHAR *to, unsigned tenths) {
    to = put_int(to, tenths / 10);
    *to++ = L'.';
    return put_int(to, tenths % 10);
}

/* bytes * scale / GB, exact, half to even */
static unsigned in_gb(UINT64 bytes, unsigned scale) {
    UINT64 v = bytes * scale, whole = v >> GB_SHIFT, rest = v & ((1ull << GB_SHIFT) - 1), half = 1ull << (GB_SHIFT - 1);
    return (unsigned)(whole + (rest > half || (rest == half && (whole & 1))));
}

static WCHAR *put_speed(WCHAR *to, double bps) {
    if (bps >= 1048576) return put(put_tenths(to, round_even(bps / 1048576 * 10)), L" MB/s");
    return put(put_int(to, round_even(bps / 1024)), L" KB/s");
}

static const Glyph *glyph(Font f, WCHAR c) {
    for (const Glyph *g = glyphs + f.first, *end = g + f.count; g < end; g++) if (g->c == c) return g;
    return glyphs + f.first;
}

static int text_width(Font f, const WCHAR *text) {
    int w = 0;
    for (; *text; text++) w += glyph(f, *text)->advance;
    return w;
}

typedef struct { UINT32 *px; int w, h; } Canvas;

static void fill(Canvas *c, int x0, int y0, int x1, int y1, UINT32 colour) {  /* x1 and y1 excluded */
    x1 = min(x1, c->w);  /* rounding can put the last cell of the strip a pixel over the edge */
    for (int y = y0; x0 < x1 && y < y1; y++) __stosd((unsigned long *)c->px + y * c->w + x0, colour, x1 - x0);
}

static void text_at(Canvas *c, int x, int y, Font f, const WCHAR *text, const UINT32 *ink) {
    for (; *text; text++) {
        const Glyph *g = glyph(f, *text);
        const BYTE *bits = glyph_bits + g->bits;
        for (int j = 0; j < g->h; j++) {
            UINT32 *to = c->px + (y + g->y + j) * c->w + x + g->x;
            for (int i = 0; i < g->w; i++, bits++) if (*bits && x + g->x + i < c->w) to[i] = ink[*bits];
        }
        x += g->advance;
    }
}

/* A rounded bar whose last pixel is x + extent. */
static void bar(Canvas *c, int x, int y, int extent, const signed char *insets, int rows, UINT32 colour) {
    for (int j = 0; j < rows; j++) fill(c, x + insets[2 * j], y + j, x + extent + 1 - insets[2 * j + 1], y + j + 1, colour);
}

/* ---------------------------------------------------------------- panel */

typedef struct { WCHAR value[24], detail[48]; int meter, points; BYTE y[HISTORY]; } RowView;  /* y: line height, 50..86 */
static double history[PANEL_ROWS][HISTORY];
static int samples[PANEL_ROWS];
static RowView shown[PANEL_ROWS];

static void row_view(RowView *v, int row, const Readings *r, double top_y) {
    double level = 0;
    int ok = 1;
    memset(v, 0, sizeof *v);
    v->meter = -1;
    WCHAR *value = v->value, *detail = v->detail;
    switch (row) {
    case GPU:
        if (!(ok = r->gpu_ok)) break;
        put(put_int(value, r->util), L"%");
        put(put_int(put(put_int(detail, r->temp), L" \x00b0" L"C  \x00b7  "), round_even(r->milliwatts / 1000.0)), L" W");
        level = r->util / 100.0;
        break;
    case VRAM:
    case RAM: {
        UINT64 used = row == RAM ? r->ram_used : r->vram_used, total = row == RAM ? r->ram_total : r->vram_total;
        if (!(ok = row == RAM ? r->ram_ok : r->gpu_ok)) break;
        put(put_int(put(put_tenths(value, in_gb(used, 10)), L" / "), in_gb(total, 1)), L" GB");
        level = (double)used / (double)total;
        break;
    }
    case CPU:
        if (!(ok = r->cpu_ok)) break;
        put(put_int(value, round_even(r->load)), L"%");
        put(put_tenths(detail, round_even(r->ghz * 10)), L" GHz");
        level = r->load / 100;
        break;
    case NET_ROW:
        if (!(ok = r->net_ok)) break;
        put_speed(put(value, L"\x2193 "), r->down);
        put_speed(put(detail, L"\x2191 "), r->up);
        level = r->down;
        break;
    case DISK_ROW:
        if (!(ok = r->disk_ok)) break;
        put(put_int(value, in_gb(r->disk_free, 1)), L" GB free");
        put_speed(put(put_speed(put(detail, L"Read "), r->read), L"  \x00b7  Write "), r->write);
        level = r->read + r->write;
    }
    if (!ok) { put(value, L"unavailable"); return; }
    double *h = history[row], top = 1;
    if (samples[row] == HISTORY) for (int i = 1; i < HISTORY; i++) h[i - 1] = h[i];
    else samples[row]++;
    h[samples[row] - 1] = level;
    if (row == NET_ROW || row == DISK_ROW) {
        top = 1048576;
        for (int i = 0; i < samples[row]; i++) top = max(top, h[i]);
    } else {
        v->meter = max(round_even((RIGHT - LEFT) * min(level, 1)), 3);  /* a transfer speed has no full mark */
    }
    if (row == DISK_ROW && r->disk_total)  /* how full the drive is, under the graph of its activity */
        v->meter = max(round_even((RIGHT - LEFT) * (1 - (double)r->disk_free / (double)r->disk_total)), 3);
    v->points = samples[row];
    for (int i = 0; i < v->points; i++) v->y[i] = (BYTE)((int)(top_y + 86 - min(h[i] / top, 1) * 36) - (int)top_y);
}

static void draw_graph(Canvas *c, int y, const RowView *v) {
    const double step = (double)(RIGHT - LEFT) / (HISTORY - 1);
    int n = v->points, x[HISTORY];
    if (n < 2) return;
    for (int i = 0; i < n; i++) x[i] = (int)(RIGHT - (n - 1 - i) * step);
    for (int i = 0; i + 1 < n; i++) {  /* the shade under the line, column by column */
        int dx = x[i + 1] - x[i], dy = v->y[i + 1] - v->y[i];
        for (int k = 0; k <= dx; k++) {
            /* where the line enters the pixel column, on its higher side: floor(num / (2 * dx)) + 1 */
            int num = (2 * k - (dy > 0 ? 1 : -1)) * dy, down = dy ? (num + 256 * 2 * dx) / (2 * dx) - 256 + 1 : 0;
            down = max(down, min(dy, 0));
            UINT32 *to = c->px + (y + v->y[i] + down) * c->w + x[i] + k;
            for (int rows = 88 - v->y[i] - down; rows > 0; rows--, to += c->w) *to = CARD_FILL;
        }
    }
    for (int i = 0; i + 1 < n; i++) {
        const signed char *s = line_spans + line_index[(x[i + 1] - x[i] - 6) * 73 + v->y[i + 1] - v->y[i] + 36];
        int at = y + v->y[i] + s[0], rows = s[1];
        for (s += 2; rows--; at++, s += 2) fill(c, x[i] + s[0], at, x[i] + s[1], at + 1, ACCENT);
    }
}

static void draw_apps(Canvas *c, const AppList *apps) {
    static const Font font = DETAIL;
    fill(c, CORNER, APPS_TOP, WIDTH - CORNER, APPS_TOP + APPS_HEIGHT, CARD);
    for (int i = 0; i < apps->count; i++) {
        WCHAR value[24], name[50];
        int y = APPS_TOP + 17 + i * APP_LINE, n = lstrlenW(apps->name[i]);
        put(put_tenths(value, in_gb(apps->bytes[i], 10)), L" GB");
        int start = RIGHT - text_width(font, value);
        lstrcpyW(name, apps->name[i]);
        while (n > 1 && LEFT + text_width(font, name) > start - 16) { name[--n] = 0; name[n - 1] = 0x2026; }
        text_at(c, LEFT, y, font, name, ON_CARD_DETAIL);
        text_at(c, start, y, font, value, ON_CARD_LABEL);
    }
}

/* Draws the rows that changed; returns the first and last + 1 pixel row touched, or an empty range. */
API void draw_panel(const Readings *r, const AppList *apps, UINT32 *px, int all, int *from, int *to) {
    static const WCHAR *names[PANEL_ROWS] = {L"GPU", L"V\xe000M", L"CPU", L"\xe000M", L"Network", L"Disk"};
    static const BYTE place[PANEL_ROWS] = {0, 1, 2, 3, 5, 4};  /* the disk goes above the network */
    static const Font label = LABEL, detail = DETAIL, value = VALUE;
    static RowView v;
    static AppList apps_shown;
    Canvas c = {px, WIDTH, HEIGHT};
    *from = HEIGHT;
    *to = 0;
    if (all) {
        fill(&c, 1, 1, WIDTH - 1, HEIGHT - 1, CARD);
        fill(&c, CORNER, 0, WIDTH - CORNER, 1, EDGE);
        fill(&c, CORNER, HEIGHT - 1, WIDTH - CORNER, HEIGHT, EDGE);
        for (int y = CORNER; y < HEIGHT - CORNER; y++) px[y * WIDTH] = px[y * WIDTH + WIDTH - 1] = EDGE;
        for (int y = 0; y < 2 * CORNER; y++)
            for (int x = 0; x < 2 * CORNER; x++)
                px[(y < CORNER ? y : HEIGHT - 2 * CORNER + y) * WIDTH + (x < CORNER ? x : WIDTH - 2 * CORNER + x)] =
                    corners[y * 2 * CORNER + x];
    }
    for (int i = 0; i < PANEL_ROWS; i++) {
        int y = 18 + place[i] * ROW + (i > RAM ? APPS_HEIGHT : 0);
        row_view(&v, i, r, y);
        if (!all && !memcmp(&v, &shown[i], sizeof v)) continue;
        shown[i] = v;
        fill(&c, CORNER, y, WIDTH - CORNER, y + 96, CARD);
        text_at(&c, LEFT, y + 18, label, names[i], ON_CARD_LABEL);
        text_at(&c, RIGHT - text_width(value, v.value), y + 26, value, v.value, ON_CARD_VALUE);
        text_at(&c, LEFT, y + 38, detail, v.detail, ON_CARD_DETAIL);
        draw_graph(&c, y, &v);
        if (v.meter >= 0) {
            bar(&c, LEFT, y + 92, RIGHT - LEFT, panel_bar, PANEL_BAR_ROWS, CARD_TRACK);
            bar(&c, LEFT, y + 92, v.meter, panel_bar, PANEL_BAR_ROWS, ACCENT);
        }
        *from = min(*from, y);
        *to = max(*to, y + 96);
    }
    if (all || memcmp(apps, &apps_shown, sizeof apps_shown)) {
        draw_apps(&c, apps);
        apps_shown = *apps;
        *from = min(*from, APPS_TOP);
        *to = max(*to, APPS_TOP + APPS_HEIGHT);
    }
    if (all) { *from = 0; *to = HEIGHT; }
}

/* ---------------------------------------------------------------- strip */

/* Fixed cell widths, so nothing shifts as the numbers change. */
static const short cell_width[ROWS] = {112, 92, 80, 92, 88};
typedef struct { int width; WCHAR value[ROWS][16], up[16]; short meter[ROWS]; } StripView;
static StripView strip_shown;

/* Drops the least important readings until the rest fit; returns a bit per cell kept. */
API unsigned fit(int room) {
    static const BYTE drop[ROWS] = {NET_ROW, VRAM, RAM, CPU, GPU};
    unsigned keep = (1 << ROWS) - 1;
    for (int d = 0; ; d++) {
        int need = -MIN_GAP;
        for (int i = 0; i < ROWS; i++) if (keep >> i & 1) need += cell_width[i] + MIN_GAP;
        if (!keep || need <= room) return keep;
        keep &= ~(1u << drop[d]);
    }
}

API void strip_view(StripView *v, const Readings *r, int width) {
    memset(v, 0, sizeof *v);
    v->width = width;
    for (int i = 0; i < ROWS; i++) { put(v->value[i], L"\x2013"); v->meter[i] = -1; }
    put(v->up, L"\x2013");
    double level[ROWS] = {-1, -1, -1, -1, -1};
    if (r->gpu_ok) {
        put(put_int(put(put_int(v->value[GPU], r->util), L"%  "), r->temp), L"\x00b0");
        put(put_tenths(v->value[VRAM], in_gb(r->vram_used, 10)), L" G");
        level[GPU] = r->util / 100.0;
        level[VRAM] = (double)r->vram_used / (double)r->vram_total;
    }
    if (r->cpu_ok) { put(put_int(v->value[CPU], round_even(r->load)), L"%"); level[CPU] = r->load / 100; }
    if (r->ram_ok) {
        put(put_tenths(v->value[RAM], in_gb(r->ram_used, 10)), L" G");
        level[RAM] = (double)r->ram_used / (double)r->ram_total;
    }
    if (r->net_ok) { put_speed(v->value[NET_ROW], r->down); put_speed(v->up, r->up); }
    for (int i = 0; i < ROWS; i++)
        if (level[i] > 0) v->meter[i] = (short)max(round_even((cell_width[i] - 1) * min(level[i], 1)), 2);
}

/* One row of cells; px is width * STRIP_HEIGHT. */
API void draw_strip(const StripView *v, UINT32 *px) {
    static const WCHAR *names[ROWS] = {L"GPU", L"V\xe000M", L"CPU", L"\xe000M"};
    static const Font key = KEY, figure = FIGURE, small = NET;
    Canvas c = {px, v->width, STRIP_HEIGHT};
    unsigned keep = fit(v->width);
    int used = 0, count = 0;
    for (int i = 0; i < ROWS; i++) if (keep >> i & 1) { used += cell_width[i]; count++; }
    double gap = min((double)(v->width - used) / max(count - 1, 1), MAX_GAP);
    int x = round_even((v->width - used - gap * (count - 1)) / 2);
    fill(&c, 0, 0, v->width, STRIP_HEIGHT, STRIP_BASE);
    for (int i = 0; i < ROWS; i++) {
        if (!(keep >> i & 1)) continue;
        int end = x + cell_width[i];
        if (i == NET_ROW) {  /* two quiet lines, like the clock beside it */
            for (int k = 0; k < 2; k++) {
                const WCHAR *text = k ? v->up : v->value[i], *arrow = k ? L"\x2191" : L"\x2193";
                int start = end - text_width(small, text), y = k ? 25 : 9;
                text_at(&c, start, y, small, text, ON_STRIP_NET);
                text_at(&c, start - 5 - text_width(small, arrow), y, small, arrow, ON_STRIP_ARROW);
            }
        } else {
            text_at(&c, x, 23, key, names[i], ON_STRIP_KEY);
            text_at(&c, end - text_width(figure, v->value[i]), 23, figure, v->value[i], ON_STRIP_VALUE);
            bar(&c, x, 29, cell_width[i] - 1, strip_bar, STRIP_BAR_ROWS, STRIP_TRACK);
            if (v->meter[i] >= 0) bar(&c, x, 29, v->meter[i], strip_bar, STRIP_BAR_ROWS, ACCENT);
        }
        x = round_even(end + gap);
    }
}

/* How far icons reach into the lower row of a picture of the icon area (blank = all zero). */
API int used_width(const UINT32 *px, int w, int h) {
    int used = 0;
    for (int y = h / 2 + 4; y < h; y++)
        for (int x = w - 1; x >= used; x--) if (px[y * w + x]) used = x + 1;
    return used;
}

/* ---------------------------------------------------------------- windows */

typedef struct { HDC dc; HBITMAP bitmap; HGDIOBJ previous; UINT32 *px; int w, h; } Surface;

static void surface_free(Surface *s) {
    if (s->bitmap) { SelectObject(s->dc, s->previous); DeleteObject(s->bitmap); }
    if (s->dc) DeleteDC(s->dc);
    memset(s, 0, sizeof *s);
}

static int surface_make(Surface *s, int w, int h) {
    if (s->bitmap && s->w == w && s->h == h) return 1;
    surface_free(s);
    BITMAPINFO info = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32}};
    if ((s->dc = CreateCompatibleDC(NULL))) s->bitmap = CreateDIBSection(s->dc, &info, 0, (void **)&s->px, NULL, 0);
    if (!s->bitmap) { surface_free(s); return 0; }
    s->previous = SelectObject(s->dc, s->bitmap);
    s->w = w;
    s->h = h;
    return 1;
}

static struct { HWND hwnd; Surface image; POINT at; int repaint; } panel = {.repaint = 1};
static struct { HWND hwnd, owner; Surface image; POINT at; int stale; } strip;
static struct { int due, age, ok, used; RECT area; } icons;
static struct { RECT monitor; int monitor_age, taskbar_age; HWND taskbar; } layout;
static UINT shell_hook;
static ULONGLONG settle_until;  /* until then the strip follows the taskbar every SETTLE_STEP_MS */

static int show(HWND hwnd, int visible) {
    if (!IsWindowVisible(hwnd) != !visible) ShowWindow(hwnd, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    return visible;
}

static int paint(HWND hwnd, Surface *s, POINT at, const RECT *dirty) {
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    SIZE size = {s->w, s->h};
    POINT zero = {0, 0};
    UPDATELAYEREDWINDOWINFO u = {sizeof u, NULL, &at, &size, s->dc, &zero, 0, &blend, ULW_ALPHA, dirty};
    int ok = UpdateLayeredWindowIndirect(hwnd, &u);
    return check(F_PAINT, ok, "Painting failed", ok ? 0 : GetLastError());
}

static LRESULT CALLBACK panel_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_WINDOWPOSCHANGING) {  /* never come above other windows */
        WINDOWPOS *pos = (WINDOWPOS *)l;
        pos->hwndInsertAfter = HWND_BOTTOM;
        pos->flags &= ~SWP_NOZORDER;
    } else if (msg == WM_DISPLAYCHANGE) {
        panel.repaint = strip.stale = 1;
        icons.due = 2;
        layout.monitor_age = layout.taskbar_age = 0;
    } else if (msg == shell_hook && shell_hook) {
        switch (w & 0x7fff) {
        case HSHELL_WINDOWCREATED: case HSHELL_WINDOWDESTROYED: case HSHELL_WINDOWACTIVATED: case HSHELL_WINDOWREPLACED:
        case 16:  /* HSHELL_MONITORCHANGED */
            icons.due = 2;  /* now, and once more after the taskbar has settled */
            break;
        case 53: case 54:  /* a window starts or stops spanning a monitor: the taskbar goes down or comes back up */
            settle_until = GetTickCount64() + SETTLE_MS;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

/* Layered, click-through, tool window (no taskbar/Alt+Tab), never activated. */
#define STYLES (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)

/* Owned by the desktop, so "Show desktop" leaves it visible. An Explorer restart takes it along; this makes a new one. */
static int panel_window(void) {
    if (panel.hwnd && IsWindow(panel.hwnd)) return 1;
    HWND desktop = FindWindowW(L"Progman", NULL);
    panel.hwnd = NULL;
    if (!desktop) return 0;
    panel.hwnd = CreateWindowExW(STYLES, L"ResourceWidget", L"Resource widget", WS_POPUP, 0, 0, WIDTH, HEIGHT, desktop,
                                 NULL, NULL, NULL);
    if (!check(F_WINDOW, panel.hwnd != NULL, "Creating a window failed", GetLastError())) return 0;
    RegisterShellHookWindow(panel.hwnd);
    panel.repaint = 1;
    icons.due = 2;
    layout.taskbar_age = 0;
    SetWindowPos(panel.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return 1;
}

static BOOL CALLBACK each_monitor(HMONITOR monitor, HDC dc, RECT *r, LPARAM found) {
    if (r->bottom - r->top <= r->right - r->left) return TRUE;
    *(RECT *)found = *r;
    return FALSE;
}

static RECT monitor_rect(HWND hwnd) {
    MONITORINFO info = {sizeof info};
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info);
    return info.rcMonitor;
}

/* A two-row horizontal taskbar on a portrait monitor? */
static int fits_strip(HWND tb, RECT *r) {
    if (!GetWindowRect(tb, r)) return 0;
    RECT m = monitor_rect(tb);
    return m.bottom - m.top > m.right - m.left && r->bottom - r->top >= TWO_ROW_TASKBAR
           && r->right - r->left > r->bottom - r->top;
}

/* Looking through all windows takes 1.1 million cycles, checking a known one 10 thousand. */
static HWND portrait_taskbar(RECT *r) {
    if (layout.taskbar && fits_strip(layout.taskbar, r)) return layout.taskbar;
    if (!layout.taskbar && layout.taskbar_age && --layout.taskbar_age) return NULL;
    layout.taskbar_age = RECHECK_TICKS;
    HWND tb = NULL;
    while ((tb = FindWindowExW(NULL, tb, L"Shell_SecondaryTrayWnd", NULL)) && !fits_strip(tb, r)) ;
    return layout.taskbar = tb;
}

/* Finds how far app icons reach into the lower row. The taskbar paints them itself, so the strip is not in the
   picture (MSAA and UI Automation see no buttons on such taskbars). That costs Explorer about 2 ms, so it is asked
   when windows opened, closed or were activated, and every RECHECK_TICKS for what sends no message (pinning). */
static int read_icons(HWND tb) {
    HWND list = FindWindowExW(FindWindowExW(tb, NULL, L"WorkerW", NULL), NULL, L"MSTaskListWClass", NULL);
    RECT area;
    if (!list || !GetWindowRect(list, &area)) {
        icons.ok = 0;
        return check(F_TASKBAR, 0, "Task list window not found", GetLastError());
    }
    if (icons.ok && !icons.due && ++icons.age < RECHECK_TICKS && EqualRect(&area, &icons.area)) return 1;
    if (icons.due) icons.due--;
    icons.age = 0;
    icons.area = area;
    Surface s = {0};
    icons.ok = surface_make(&s, area.right - area.left, area.bottom - area.top) && PrintWindow(list, s.dc, 0);
    long error = GetLastError();
    if (icons.ok) icons.used = used_width(s.px, s.w, s.h);
    surface_free(&s);
    return check(F_TASKBAR, icons.ok, "Reading taskbar icons failed", error);
}

/* Owned by the taskbar, so it stays just above it. Fails when the taskbar has just gone; the next tick tries again. */
static int strip_window(HWND tb) {
    if (strip.hwnd && IsWindow(strip.hwnd)) {
        if (strip.owner == tb) return 1;
        DestroyWindow(strip.hwnd);
    }
    strip.hwnd = CreateWindowExW(STYLES | WS_EX_TOPMOST, L"ResourceStrip", L"Resource strip", WS_POPUP, 0, 0, 1, 1, tb,
                                 NULL, NULL, NULL);
    strip.owner = tb;
    strip.stale = 1;
    icons.ok = 0;
    return check(F_WINDOW, strip.hwnd != NULL, "Creating a window failed", GetLastError());
}

/* Keeps the strip directly above the taskbar, so whatever covers the taskbar covers the strip too. When a window
   spans the whole monitor, Windows takes "topmost" away from the taskbar but not from the strip, which would then
   stay above a fullscreen video. Hiding it instead is wrong: invisible overlays (screenshot tools) span it as well. */
API void stack_strip(void) {
    if (GetWindow(strip.hwnd, GW_HWNDNEXT) == strip.owner) return;
    HWND over = GetWindow(strip.owner, GW_HWNDPREV);
    SetWindowPos(strip.hwnd, over ? over : HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static void tick_strip(const Readings *r) {
    RECT tb_rect, tray_rect;
    HWND tb = portrait_taskbar(&tb_rect);
    if (!tb) {
        if (strip.hwnd) show(strip.hwnd, 0);
        return;
    }
    if (!strip_window(tb)) return;
    HWND tray = FindWindowExW(tb, NULL, L"TrayNotifyWnd", NULL);
    /* If the icons cannot be read, show nothing over them. */
    if (!read_icons(tb) || !tray || !GetWindowRect(tray, &tray_rect)) { show(strip.hwnd, 0); return; }
    POINT at = {tb_rect.left + STRIP_LEFT, tb_rect.bottom - STRIP_HEIGHT - 2};
    if (icons.used) at.x = max(at.x, icons.area.left + icons.used + STRIP_PAD);
    int width = tray_rect.left - STRIP_PAD - at.x;
    if (!fit(width)) { show(strip.hwnd, 0); return; }
    static StripView v;
    strip_view(&v, r, width);
    if (strip.stale || at.x != strip.at.x || at.y != strip.at.y || memcmp(&v, &strip_shown, sizeof v)) {
        strip.stale = 1;
        if (check(F_PAINT, surface_make(&strip.image, width, STRIP_HEIGHT), "No memory for a picture", GetLastError())) {
            draw_strip(&v, strip.image.px);
            strip.stale = !paint(strip.hwnd, &strip.image, at, NULL);
        }
        if (strip.stale) { show(strip.hwnd, 0); return; }
        strip_shown = v;
        strip.at = at;
    }
    stack_strip();
    show(strip.hwnd, 1);
}

static void tick_panel(const Readings *r) {
    RECT m, dirty = {0, 0, WIDTH, 0};
    if (--layout.monitor_age < 0) {
        layout.monitor_age = RECHECK_TICKS;
        SetRectEmpty(&layout.monitor);
        EnumDisplayMonitors(NULL, NULL, each_monitor, (LPARAM)&layout.monitor);
    }
    m = layout.monitor;
    if (!show(panel.hwnd, m.right != m.left)) return;
    POINT at = {m.right - WIDTH - MARGIN_RIGHT, m.top + MARGIN_TOP};
    if (!panel.image.bitmap || at.x != panel.at.x || at.y != panel.at.y) panel.repaint = 1;
    if (!check(F_PAINT, surface_make(&panel.image, WIDTH, HEIGHT), "No memory for a picture", GetLastError())) return;
    static AppList apps;
    static UINT32 apps_size = 0x100000;
    static int apps_age;
    if (--apps_age < 0) { read_apps(&apps, &apps_size); apps_age = RECHECK_TICKS - 1; }
    draw_panel(r, &apps, panel.image.px, panel.repaint, (int *)&dirty.top, (int *)&dirty.bottom);
    if (dirty.top < dirty.bottom) panel.repaint = !paint(panel.hwnd, &panel.image, at, panel.repaint ? NULL : &dirty);
    panel.at = at;
}

static void tick(void) {
    static unsigned count;
    if (++count % REPAINT_TICKS == 0) panel.repaint = strip.stale = 1;  /* in case Windows lost the picture */
    Readings r = {0};
    read_gpu(&r);
    read_cpu(&r);
    read_ram(&r);
    read_net(&r);
    read_disk(&r);
    if (panel_window()) tick_panel(&r);
    tick_strip(&r);
    /* NVML touches 20 MB once while starting; hand that back to other programs. */
    if (count == TRIM_TICK) SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static int register_classes(void) {
    WNDCLASSW c = {.lpfnWndProc = panel_proc, .lpszClassName = L"ResourceWidget"};
    WNDCLASSW s = {.lpfnWndProc = DefWindowProcW, .lpszClassName = L"ResourceStrip"};
    return RegisterClassW(&c) && RegisterClassW(&s);
}

#ifdef TEST
API void test_read(Readings *r) { read_gpu(r); read_cpu(r); read_ram(r); read_net(r); read_disk(r); }
API int test_strip_on(HWND taskbar) { register_classes(); return strip_window(taskbar); }
API HWND test_strip_window(void) { return strip.hwnd; }
API void test_surface_cycle(int n) {
    for (Surface s = {0}; n--; surface_free(&s)) {
        surface_make(&s, 100, 40);
        surface_make(&s, 200, 40);
        surface_make(&s, 0x7fffffff, 1);  /* no memory for it */
    }
}
#else
void __stdcall start(void) {
    CreateMutexW(NULL, FALSE, L"ResourceWidget.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);
    DWORD n = GetModuleFileNameW(NULL, log_path, MAX_PATH);
    if (n > 4 && n < MAX_PATH) lstrcpyW(log_path + n - 4, L".log"); else log_path[0] = 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ImmDisableIME((DWORD)-1);  /* no text input here, so no input-method windows */
    if (!register_classes()) { log_line("Stopped: no window class", GetLastError()); ExitProcess(1); }
    shell_hook = RegisterWindowMessageW(L"SHELLHOOK");
    log_line("Started", 0);
    Readings first = {0};  /* rates need two samples */
    read_cpu(&first);
    read_net(&first);
    read_disk(&first);
    Sleep(200);
    ULONGLONG next = GetTickCount64();
    for (;;) {
        tick();
        ULONGLONG now = GetTickCount64();
        next = next + INTERVAL_MS > now ? next + INTERVAL_MS : now + INTERVAL_MS;
        while (now < next) {
            DWORD wait = (DWORD)(next - now);
            if (now < settle_until) {
                if (strip.hwnd && IsWindowVisible(strip.hwnd)) stack_strip();
                wait = min(wait, SETTLE_STEP_MS);
            }
            MsgWaitForMultipleObjectsEx(0, NULL, wait, QS_SENDMESSAGE | QS_POSTMESSAGE, 0);
            MSG m;
            while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            now = GetTickCount64();
        }
    }
}
#endif
