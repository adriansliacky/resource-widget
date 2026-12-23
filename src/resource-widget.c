/* Resource readout, click-through: a panel on the wallpaper behind all windows, and one line in the empty lower half
   of a two-row taskbar. One thread, a refresh every 2 seconds, no C runtime. Settings: resource-widget.ini beside the
   exe, made on the first start from resource-widget.example.ini. Build and test: build.ps1. */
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
#include <shellscalingapi.h>
#include <d3dkmthk.h>

/* Lengths are for 100% display scaling; S() turns them into pixels of the picture being drawn. */
enum { INTERVAL_MS = 2000, WIDTH = 480, ROW = 112, ROW_DRAWN = 96, STRIP_ROWS = 5, PANEL_ROWS = 6, TOP = 18, BOTTOM = 2,
       LEFT = 24, RIGHT = WIDTH - 24, CORNER = 13, APPS = 4, APP_LINE = 20, APPS_HEIGHT = APPS * APP_LINE + 4,
       HISTORY = 70,  /* samples per graph, a bit over two minutes */
       STRIP_HEIGHT = 34, TWO_ROW_TASKBAR = 70, STRIP_PAD = 8, MIN_GAP = 16, MAX_GAP = 30,
       RECHECK_TICKS = 5, REPAINT_TICKS = 32, GPU_RETRY_TICKS = 15, TRIM_TICK = 3, MAX_ADAPTERS = 32,
       TASKBAR_WAIT_MS = 200, SETTLE_MS = 1000, SETTLE_STEP_MS = 50 };  /* the taskbar moves 50 to 200 ms after the shell says so */
enum { GPU, VRAM, CPU, RAM, NET_ROW, DISK_ROW };  /* the strip has the first STRIP_ROWS, the panel all */
#define GB_SHIFT 30

/* Colours are premultiplied 0xAARRGGBB, what UpdateLayeredWindow takes. */
#define CARD 0xcd181818
#define CARD_EDGE 0x1c1c1c1c
#define CARD_FILL 0xd3272c2e   /* under the line of a graph */
#define CARD_TRACK 0xd3333333  /* the empty part of a bar */
#define STRIP_BASE 0x01000000
#define STRIP_TRACK 0x1e1e1e1e
#define ACCENT 0xff96bed7
#define GREY(v) (0xff000000 | (v) * 0x010101)

static int scale = 100;
static int S(int length) { return (length * scale + 50) / 100; }

typedef struct {
    int gpu_ok, util, temp, milliwatts;  /* temp and milliwatts are -1 when the card does not tell */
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

/* Growth per second between two samples of a counter; 0 at first and when it went back. */
API double rate(UINT64 before, UINT64 now, double passed) {
    return passed > 0 && now > before ? (double)(now - before) / passed : 0;
}

/* NVIDIA's own library: the only source of the power draw in watts. */
static struct {
    HMODULE dll;
    int retry;
    int (*init)(void), (*shutdown)(void), (*handle)(unsigned, void **), (*util)(void *, unsigned *),
        (*temp)(void *, int, unsigned *), (*power)(void *, unsigned *), (*memory)(void *, UINT64 *);
} nv;

static int nvidia_open(void) {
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

API int read_nvidia(Readings *r) {
    if (nv.retry > 0) { nv.retry--; return 0; }
    void *h;
    unsigned util[2], temp, power;
    UINT64 mem[3];  /* total, free, used */
    int rc = nv.dll ? 0 : nvidia_open();
    if (!rc) {
        /* Fetch the handle each time: it goes stale after a driver reset or update. */
        (rc = nv.handle(0, &h)) || (rc = nv.util(h, util)) || (rc = nv.memory(h, mem));
        /* Init is counted: without the shutdown, a new init does nothing and a reset driver never comes back. */
        if (rc) { nv.shutdown(); FreeLibrary(nv.dll); nv.dll = NULL; }
    }
    if (rc) { nv.retry = GPU_RETRY_TICKS; return 0; }
    r->temp = nv.temp(h, 0, &temp) ? -1 : (int)temp;  /* some laptop cards refuse these two */
    r->milliwatts = nv.power(h, &power) ? -1 : (int)power;
    r->gpu_ok = 1; r->util = util[0]; r->vram_used = mem[2]; r->vram_total = mem[0];
    return 1;
}

/* Any card, from the Windows graphics kernel, where Task Manager gets its numbers too. */
enum { MAX_CARDS = 32, MAX_ENGINES = 64 };
static struct { D3DKMT_HANDLE handle; LUID luid; int shares_ram; UINT64 memory, busy[MAX_ENGINES]; double at; } card;

static void card_close(void) {
    D3DKMT_CLOSEADAPTER c = {card.handle};
    if (card.handle) D3DKMTCloseAdapter(&c);
    memset(&card, 0, sizeof card);
}

static long card_ask(D3DKMT_HANDLE handle, KMTQUERYADAPTERINFOTYPE what, void *answer, UINT size) {
    D3DKMT_QUERYADAPTERINFO q = {handle, what, answer, size};
    return D3DKMTQueryAdapterInfo(&q);
}

/* Picks the real card with the most memory of its own: the fast one in a laptop with two. */
static long card_open(void) {
    static D3DKMT_ADAPTERINFO list[MAX_CARDS];
    D3DKMT_ENUMADAPTERS2 all = {MAX_CARDS, list};
    UINT64 best = 0;
    long rc = D3DKMTEnumAdapters2(&all);
    if (rc) return rc;
    for (ULONG i = 0; i < all.NumAdapters; i++) {
        D3DKMT_ADAPTERTYPE type = {0};
        D3DKMT_SEGMENTSIZEINFO size = {0};
        D3DKMT_CLOSEADAPTER unused = {list[i].hAdapter};
        if (!card_ask(list[i].hAdapter, KMTQAITYPE_ADAPTERTYPE, &type, sizeof type) && type.RenderSupported
            && !type.SoftwareDevice && !card_ask(list[i].hAdapter, KMTQAITYPE_GETSEGMENTSIZE, &size, sizeof size)
            && size.DedicatedVideoMemorySize + 1 > best) {
            best = size.DedicatedVideoMemorySize + 1;
            unused.hAdapter = card.handle;
            card.handle = list[i].hAdapter;
            card.luid = list[i].AdapterLuid;
            /* Built-in graphics have little or no memory of their own and work in RAM. */
            card.shares_ram = size.DedicatedVideoMemorySize < 1ull << GB_SHIFT;
            card.memory = size.DedicatedVideoMemorySize + (card.shares_ram ? size.SharedSystemMemorySize : 0);
        }
        if (unused.hAdapter) D3DKMTCloseAdapter(&unused);
    }
    return card.handle ? 0 : ERROR_NOT_FOUND;
}

API long read_any_gpu(Readings *r) {
    static D3DKMT_QUERYSTATISTICS q;
    D3DKMT_ADAPTER_PERFDATA perf = {0};
    long rc = card.handle ? 0 : card_open();
    if (rc) return rc;
    memset(&q, 0, sizeof q);
    q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    q.AdapterLuid = card.luid;
    if ((rc = D3DKMTQueryStatistics(&q))) { card_close(); return rc; }
    ULONG segments = q.QueryResult.AdapterInformation.NbSegments;
    ULONG engines = min(q.QueryResult.AdapterInformation.NodeCount, MAX_ENGINES);
    UINT64 used = 0;
    for (ULONG i = 0; i < segments; i++) {
        memset(&q, 0, sizeof q);
        q.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
        q.AdapterLuid = card.luid;
        q.QuerySegment.SegmentId = i;
        if (!D3DKMTQueryStatistics(&q) && (card.shares_ram || !q.QueryResult.SegmentInformation.Aperture))
            used += q.QueryResult.SegmentInformation.BytesResident;
    }
    double now = seconds(), passed = card.at ? now - card.at : 0, busiest = 0;
    for (ULONG i = 0; i < engines; i++) {  /* 3D, copy, video and so on: like Task Manager, show the busiest */
        memset(&q, 0, sizeof q);
        q.Type = D3DKMT_QUERYSTATISTICS_NODE;
        q.AdapterLuid = card.luid;
        q.QueryNode.NodeId = i;
        if (D3DKMTQueryStatistics(&q)) continue;
        UINT64 busy = q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;  /* in 100 ns */
        busiest = max(busiest, rate(card.busy[i], busy, passed) / 1e7);
        card.busy[i] = busy;
    }
    card.at = now;
    r->temp = !card_ask(card.handle, KMTQAITYPE_ADAPTERPERFDATA, &perf, sizeof perf) && perf.Temperature
              ? (int)(perf.Temperature + 5) / 10 : -1;
    r->milliwatts = -1;
    r->util = round_even(min(busiest, 1) * 100);
    r->vram_used = used; r->vram_total = card.memory;
    r->gpu_ok = card.memory > 0;
    return r->gpu_ok ? 0 : ERROR_INVALID_DATA;
}

static void read_gpu(Readings *r) {
    static int retry;
    if (read_nvidia(r)) { check(F_GPU, 1, "", 0); card_close(); return; }
    if (retry > 0) { retry--; return; }
    long rc = read_any_gpu(r);
    if (!check(F_GPU, !rc, "Reading gpu failed", rc)) retry = GPU_RETRY_TICKS;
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
    for (UINT32 i = 0; i < n; i++) to[i] = name[i] < 32 || name[i] > 126 ? L'?' : name[i];  /* the characters glyph() knows */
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

/* Glyphs are drawn by GDI from the fonts of the Windows it runs on, once each, and kept as coverage 0..64. */
enum { ASCII = 95, GLYPHS = ASCII + 6 };
static const WCHAR more_glyphs[] = L"\x00b0\x00b7\x2191\x2193\x2013\x2026";  /* degree, middle dot, arrows, dash, ellipsis */
typedef struct { BYTE *bits; short advance, x, y, w, h; BYTE known; } Glyph;
typedef struct { const WCHAR *face, *older; int size, made_for; HFONT handle; Glyph glyphs[GLYPHS]; } Font;
#define SEMIBOLD(kind) L"Segoe UI Variable " kind L" Semibold", L"Segoe UI Semibold"  /* the second is for Windows 10 */
API Font label_font = {SEMIBOLD(L"Small"), 15}, detail_font = {L"Segoe UI Variable Small", L"Segoe UI", 14},
            value_font = {SEMIBOLD(L"Display"), 30}, key_font = {SEMIBOLD(L"Small"), 13},
            figure_font = {SEMIBOLD(L"Text"), 18}, net_font = {L"Segoe UI Variable Small", L"Segoe UI", 13};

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

static HDC font_dc(void) {
    static HDC dc;
    if (!dc) dc = CreateCompatibleDC(NULL);
    return dc;
}

static HFONT font_make(const WCHAR *face, int size) {
    return CreateFontW(-S(size), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, face);
}

/* Starts the font over when the scale changed. */
static void font_ready(Font *f) {
    WCHAR got[LF_FACESIZE];
    if (f->made_for == scale) return;
    if (f->handle) DeleteObject(f->handle);
    for (int i = 0; i < GLYPHS; i++) if (f->glyphs[i].bits) HeapFree(GetProcessHeap(), 0, f->glyphs[i].bits);
    memset(f->glyphs, 0, sizeof f->glyphs);
    f->handle = font_make(f->face, f->size);
    HGDIOBJ before = SelectObject(font_dc(), f->handle);
    int found = GetTextFaceW(font_dc(), LF_FACESIZE, got) && !lstrcmpiW(got, f->face);
    SelectObject(font_dc(), before);
    if (!found) { DeleteObject(f->handle); f->handle = font_make(f->older, f->size); }
    f->made_for = scale;
}

static const Glyph *glyph(Font *f, WCHAR c) {
    static const MAT2 as_is = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    int at = c - 32;
    if (c < 32 || c > 126) {
        for (at = ASCII; at < GLYPHS && more_glyphs[at - ASCII] != c; at++) ;
        if (at == GLYPHS) { c = '?'; at = c - 32; }
    }
    font_ready(f);
    Glyph *g = f->glyphs + at;
    if (g->known) return g;
    g->known = 1;
    GLYPHMETRICS m = {0};
    HGDIOBJ before = SelectObject(font_dc(), f->handle);
    DWORD size = GetGlyphOutlineW(font_dc(), c, GGO_GRAY8_BITMAP, &m, 0, NULL, &as_is);
    if (size != GDI_ERROR) g->advance = m.gmCellIncX;
    if (size && size != GDI_ERROR && (g->bits = HeapAlloc(GetProcessHeap(), 0, size))) {
        GetGlyphOutlineW(font_dc(), c, GGO_GRAY8_BITMAP, &m, size, g->bits, &as_is);
        g->x = (short)m.gmptGlyphOrigin.x; g->y = (short)-m.gmptGlyphOrigin.y;
        g->w = (short)m.gmBlackBoxX; g->h = (short)m.gmBlackBoxY;
    }
    SelectObject(font_dc(), before);
    return g;
}

API int text_width(Font *f, const WCHAR *text) {
    int w = 0;
    for (; *text; text++) w += glyph(f, *text)->advance;
    return w;
}

typedef struct { UINT32 *px; int w, h; } Canvas;

static void fill(Canvas *c, int x0, int y0, int x1, int y1, UINT32 colour) {  /* x1 and y1 excluded */
    x1 = min(x1, c->w);  /* rounding can put the last cell of the strip a pixel over the edge */
    for (int y = y0; x0 < x1 && y < y1; y++) __stosd((unsigned long *)c->px + y * c->w + x0, colour, x1 - x0);
}

/* from + (to - from) * part / 256, for all four channels, two at a time */
static UINT32 mix(UINT32 from, UINT32 to, unsigned part) {
    const UINT32 half = 0x00ff00ff;
    UINT32 a = (from & half) * (256 - part) + (to & half) * part + 0x00800080;
    UINT32 b = (from >> 8 & half) * (256 - part) + (to >> 8 & half) * part + 0x00800080;
    return (a >> 8 & half) | (b & ~half);
}

static void dot(Canvas *c, int x, int y, UINT32 colour, unsigned part) {
    if (part && x >= 0 && x < c->w && y >= 0 && y < c->h) c->px[y * c->w + x] = mix(c->px[y * c->w + x], colour, part);
}

static void text_at(Canvas *c, int x, int y, Font *f, const WCHAR *text, UINT32 colour) {
    for (; *text; text++) {
        const Glyph *g = glyph(f, *text);
        const BYTE *bits = g->bits;
        for (int j = 0; j < g->h; j++, bits += (g->w + 3) & ~3)
            for (int i = 0; i < g->w; i++) dot(c, x + g->x + i, y + g->y + j, colour, bits[i] * 4);
        x += g->advance;
    }
}

/* How much of the pixel at (x, y) lies inside a circle around (cx, cy): 0..256. */
static unsigned in_circle(int x, int y, double cx, double cy, double radius) {
    double dx = x + 0.5 - cx, dy = y + 0.5 - cy, square = dx * dx + dy * dy;
    double part = radius + 0.5 - _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(square)));
    return (unsigned)(max(0, min(part, 1)) * 256);
}

static void round_rect(Canvas *c, int x, int y, int w, int h, int radius, UINT32 colour) {
    radius = min(radius, w / 2);
    for (int j = 0; j < h; j++) {
        int far_y = j < radius ? radius : j >= h - radius ? h - radius : -1, side = far_y < 0 ? 0 : radius;
        fill(c, x + side, y + j, x + w - side, y + j + 1, colour);
        for (int i = 0; i < side; i++) {
            unsigned part = in_circle(i, j, radius, far_y, radius);
            dot(c, x + i, y + j, colour, part);
            dot(c, x + w - 1 - i, y + j, colour, part);
        }
    }
}

static void bar(Canvas *c, int x, int y, int w, int h, UINT32 colour) { round_rect(c, x, y, w, h, h / 2, colour); }

/* ---------------------------------------------------------------- panel */

typedef struct { WCHAR value[24], detail[48]; int meter, points; short y[HISTORY]; } RowView;  /* y: 1/16 pixels below the row's top */
static double history[PANEL_ROWS][HISTORY];
static int samples[PANEL_ROWS];
static RowView shown[PANEL_ROWS];
static struct { int order[PANEL_ROWS], count, apps, height; } plan;  /* the rows wanted, from the top; apps: list under RAM? */

/* Reads a list like "cpu ram apps". Returns 0 if a word is unknown or nothing is left to show. */
API int plan_rows(const WCHAR *text) {
    static const WCHAR *names[PANEL_ROWS] = {L"gpu", L"vram", L"cpu", L"ram", L"network", L"disk"};
    int ok = 1, seen = 0;
    memset(&plan, 0, sizeof plan);
    while (*text) {
        int n = 0, row = 0;
        while (*text == ' ' || *text == ',' || *text == '\t') text++;
        while (text[n] && text[n] != ' ' && text[n] != ',' && text[n] != '\t') n++;
        if (!n) break;
        while (row < PANEL_ROWS && !(lstrlenW(names[row]) == n && same_name(names[row], text, n))) row++;
        if (n == 4 && same_name(text, L"apps", 4)) plan.apps = 1;
        else if (row == PANEL_ROWS) ok = 0;
        else if (!(seen >> row & 1)) { seen |= 1 << row; plan.order[plan.count++] = row; }
        text += n;
    }
    plan.apps &= seen >> RAM & 1;
    plan.height = TOP + plan.count * ROW + (plan.apps ? APPS_HEIGHT : 0) + BOTTOM;
    return ok && plan.count;
}

static void row_view(RowView *v, int row, const Readings *r) {
    double level = 0;
    int ok = 1;
    memset(v, 0, sizeof *v);
    v->meter = -1;
    WCHAR *value = v->value, *detail = v->detail;
    switch (row) {
    case GPU:
        if (!(ok = r->gpu_ok)) break;
        put(put_int(value, r->util), L"%");
        if (r->temp >= 0) detail = put(put_int(detail, r->temp), L" \x00b0" L"C");
        if (r->temp >= 0 && r->milliwatts >= 0) detail = put(detail, L"  \x00b7  ");
        if (r->milliwatts >= 0) put(put_int(detail, round_even(r->milliwatts / 1000.0)), L" W");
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
        v->meter = max(round_even(S(RIGHT - LEFT) * min(level, 1)), S(4));  /* a transfer speed has no full mark */
    }
    if (row == DISK_ROW && r->disk_total)  /* how full the drive is, under the graph of its activity */
        v->meter = max(round_even(S(RIGHT - LEFT) * (1 - (double)r->disk_free / (double)r->disk_total)), S(4));
    v->points = samples[row];
    for (int i = 0; i < v->points; i++) v->y[i] = (short)round_even((S(86) - min(h[i] / top, 1) * S(36)) * 16);
}

/* Column by column: the shade below the line, then the line with soft edges. */
static void draw_graph(Canvas *c, int top, const RowView *v) {
    const double left = S(LEFT), step = (double)S(RIGHT - LEFT) / (HISTORY - 1), thick = max(scale, 100) / 100.0;
    int n = v->points, right = S(LEFT) + S(RIGHT - LEFT), base = top + S(88);
    if (n < 2) return;
    double start = right - (n - 1) * step;
    for (int x = max((int)start, (int)left); x < right; x++) {
        double at = max((x + 0.5 - start) / step, 0);
        int i = min((int)at, n - 2);
        double from = v->y[i] / 16.0, slope = (v->y[i + 1] / 16.0 - from) / step, y = top + from + slope * step * (at - i);
        /* A steep line covers more of a column, but never goes past where it passes through this one. */
        double reach = thick * _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(1 + slope * slope)));
        reach = min(reach, thick + (slope < 0 ? -slope : slope) / 2);
        double high = y - reach, low = min(y + reach, base);
        fill(c, x, (int)y, x + 1, base, CARD_FILL);
        for (int row = (int)high; row < low; row++) {
            double part = min(low, row + 1) - max(high, row);
            dot(c, x, row, ACCENT, (unsigned)(max(0, part) * 256));
        }
    }
}

static void draw_apps(Canvas *c, int top, const AppList *apps) {
    fill(c, S(CORNER), top, c->w - S(CORNER), top + S(APPS_HEIGHT), CARD);
    for (int i = 0; i < apps->count; i++) {
        WCHAR value[24], name[50];
        int y = top + S(17 + i * APP_LINE), n = lstrlenW(apps->name[i]);
        put(put_tenths(value, in_gb(apps->bytes[i], 10)), L" GB");
        int start = S(RIGHT) - text_width(&detail_font, value);
        lstrcpyW(name, apps->name[i]);
        while (n > 1 && S(LEFT) + text_width(&detail_font, name) > start - S(16)) { name[--n] = 0; name[n - 1] = 0x2026; }
        text_at(c, S(LEFT), y, &detail_font, name, GREY(150));
        text_at(c, start, y, &detail_font, value, GREY(190));
    }
}

/* Draws the rows that changed, S(WIDTH) x S(plan.height) at the current scale; returns the first and last + 1 pixel
   row touched, or an empty range. */
API void draw_panel(const Readings *r, const AppList *apps, UINT32 *px, int all, int *from, int *to) {
    static const WCHAR *names[PANEL_ROWS] = {L"GPU", L"VRAM", L"CPU", L"RAM", L"Network", L"Disk"};
    static RowView v;
    static AppList apps_shown;
    Canvas c = {px, S(WIDTH), S(plan.height)};
    int place = TOP, inset = S(CORNER);
    *from = c.h;
    *to = 0;
    if (all) {
        int line = max(S(1), 1);
        memset(px, 0, (size_t)c.w * c.h * 4);
        round_rect(&c, 0, 0, c.w, c.h, S(CORNER - 1), CARD_EDGE);
        round_rect(&c, line, line, c.w - 2 * line, c.h - 2 * line, S(CORNER - 1) - line, CARD);
    }
    for (int i = 0; i < plan.count; i++) {
        int row = plan.order[i], y = S(place), end = y + S(ROW_DRAWN);
        row_view(&v, row, r);
        if (all || memcmp(&v, &shown[row], sizeof v)) {
            shown[row] = v;
            fill(&c, inset, y, c.w - inset, end, CARD);
            text_at(&c, S(LEFT), y + S(18), &label_font, names[row], GREY(190));
            text_at(&c, S(RIGHT) - text_width(&value_font, v.value), y + S(26), &value_font, v.value, GREY(255));
            text_at(&c, S(LEFT), y + S(38), &detail_font, v.detail, GREY(150));
            draw_graph(&c, y, &v);
            if (v.meter >= 0) {
                bar(&c, S(LEFT), y + S(92), S(RIGHT - LEFT), end - y - S(92), CARD_TRACK);
                bar(&c, S(LEFT), y + S(92), v.meter, end - y - S(92), ACCENT);
            }
            *from = min(*from, y);
            *to = max(*to, end);
        }
        place += ROW;
        if (row != RAM || !plan.apps) continue;
        y = S(place - ROW + 100);
        if (all || memcmp(apps, &apps_shown, sizeof apps_shown)) {
            draw_apps(&c, y, apps);
            apps_shown = *apps;
            *from = min(*from, y);
            *to = max(*to, y + S(APPS_HEIGHT));
        }
        place += APPS_HEIGHT;
    }
    if (all) { *from = 0; *to = c.h; }
}

/* ---------------------------------------------------------------- strip */

/* Fixed cell widths, so nothing shifts as the numbers change. */
static const short cell_width[STRIP_ROWS] = {112, 92, 80, 92, 88};
typedef struct { int width; WCHAR value[STRIP_ROWS][16], up[16]; short meter[STRIP_ROWS]; } StripView;
static StripView strip_shown;

/* Drops the least important readings until the rest fit; returns a bit per cell kept. */
API unsigned fit(int room) {
    static const BYTE drop[STRIP_ROWS] = {NET_ROW, VRAM, RAM, CPU, GPU};
    unsigned keep = (1 << STRIP_ROWS) - 1;
    for (int d = 0; ; d++) {
        int need = -S(MIN_GAP);
        for (int i = 0; i < STRIP_ROWS; i++) if (keep >> i & 1) need += S(cell_width[i]) + S(MIN_GAP);
        if (!keep || need <= room) return keep;
        keep &= ~(1u << drop[d]);
    }
}

static void put_short_gb(WCHAR *to, UINT64 bytes) {  /* from 100 on there is no room for a decimal */
    unsigned tenths = in_gb(bytes, 10);
    put(tenths < 1000 ? put_tenths(to, tenths) : put_int(to, in_gb(bytes, 1)), L" G");
}

API void strip_view(StripView *v, const Readings *r, int width) {
    memset(v, 0, sizeof *v);
    v->width = width;
    for (int i = 0; i < STRIP_ROWS; i++) { put(v->value[i], L"\x2013"); v->meter[i] = -1; }
    put(v->up, L"\x2013");
    double level[STRIP_ROWS] = {-1, -1, -1, -1, -1};
    if (r->gpu_ok) {
        WCHAR *end = put(put_int(v->value[GPU], r->util), L"%");
        if (r->temp >= 0) put(put_int(put(end, L"  "), r->temp), L"\x00b0");
        put_short_gb(v->value[VRAM], r->vram_used);
        level[GPU] = r->util / 100.0;
        level[VRAM] = (double)r->vram_used / (double)r->vram_total;
    }
    if (r->cpu_ok) { put(put_int(v->value[CPU], round_even(r->load)), L"%"); level[CPU] = r->load / 100; }
    if (r->ram_ok) {
        put_short_gb(v->value[RAM], r->ram_used);
        level[RAM] = (double)r->ram_used / (double)r->ram_total;
    }
    if (r->net_ok) { put_speed(v->value[NET_ROW], r->down); put_speed(v->up, r->up); }
    for (int i = 0; i < STRIP_ROWS; i++)
        if (level[i] > 0) v->meter[i] = (short)max(round_even(S(cell_width[i]) * min(level[i], 1)), S(3));
}

/* One row of cells; px is width * S(STRIP_HEIGHT). */
API void draw_strip(const StripView *v, UINT32 *px) {
    static const WCHAR *names[STRIP_ROWS] = {L"GPU", L"VRAM", L"CPU", L"RAM"};
    Canvas c = {px, v->width, S(STRIP_HEIGHT)};
    unsigned keep = fit(v->width);
    int used = 0, count = 0, thick = S(3);
    for (int i = 0; i < STRIP_ROWS; i++) if (keep >> i & 1) { used += S(cell_width[i]); count++; }
    double gap = min((double)(v->width - used) / max(count - 1, 1), S(MAX_GAP));
    int x = round_even((v->width - used - gap * (count - 1)) / 2);
    fill(&c, 0, 0, c.w, c.h, STRIP_BASE);
    for (int i = 0; i < STRIP_ROWS; i++) {
        if (!(keep >> i & 1)) continue;
        int end = x + S(cell_width[i]);
        if (i == NET_ROW) {  /* two quiet lines, like the clock beside it */
            for (int k = 0; k < 2; k++) {
                const WCHAR *text = k ? v->up : v->value[i], *arrow = k ? L"\x2191" : L"\x2193";
                int start = end - text_width(&net_font, text), y = S(k ? 30 : 14);
                text_at(&c, start, y, &net_font, text, GREY(230));
                text_at(&c, start - S(5) - text_width(&net_font, arrow), y, &net_font, arrow, ACCENT);
            }
        } else {
            text_at(&c, x, S(23), &key_font, names[i], GREY(190));
            text_at(&c, end - text_width(&figure_font, v->value[i]), S(23), &figure_font, v->value[i], GREY(255));
            bar(&c, x, S(29), end - x, thick, STRIP_TRACK);
            if (v->meter[i] >= 0) bar(&c, x, S(29), v->meter[i], thick, ACCENT);
        }
        x = round_even(end + gap);
    }
}

/* How far icons reach into the lower row of a picture of the icon area (blank = all zero). */
API int used_width(const UINT32 *px, int w, int h) {
    int used = 0;
    for (int y = h / 2 + S(4); y < h; y++)
        for (int x = w - 1; x >= used; x--) if (px[y * w + x]) used = x + 1;
    return used;
}

/* ---------------------------------------------------------------- settings */

enum { AUTO = 0, MAIN = -1 };  /* or the number of a monitor, counted from the left */
#define ALL_ROWS L"gpu vram cpu ram apps disk network"
typedef struct { int panel, strip, monitor, at_left, at_bottom, margin_x, margin_y, scale, start; } Settings;  /* start: with Windows, -1 = not said */
static Settings set = {1, 1, AUTO, 0, 0, 50, 60, 0, -1};
static WCHAR exe_path[MAX_PATH + 8], ini_path[MAX_PATH + 8];

static int is_text(const WCHAR *a, const WCHAR *b) { return !lstrcmpiW(a, b); }

/* Whatever is missing or makes no sense keeps its default; the log says so. */
API void read_settings(Settings *to, const WCHAR *path) {
    static const WCHAR part[] = L"widget";
    WCHAR text[128];
    int ok = 1, n;
    to->panel = GetPrivateProfileIntW(part, L"panel", 1, path) != 0;
    to->strip = GetPrivateProfileIntW(part, L"strip", 1, path) != 0;
    to->start = min((int)GetPrivateProfileIntW(part, L"start_with_windows", -1, path), 1);
    n = GetPrivateProfileIntW(part, L"margin_x", 50, path);
    to->margin_x = n >= 0 && n <= 10000 ? n : (ok = 0, 50);
    n = GetPrivateProfileIntW(part, L"margin_y", 60, path);
    to->margin_y = n >= 0 && n <= 10000 ? n : (ok = 0, 60);
    n = GetPrivateProfileIntW(part, L"scale", 0, path);
    to->scale = !n || (n >= 50 && n <= 400) ? n : (ok = 0, 0);
    GetPrivateProfileStringW(part, L"monitor", L"auto", text, 128, path);
    n = GetPrivateProfileIntW(part, L"monitor", 0, path);
    to->monitor = is_text(text, L"auto") ? AUTO : is_text(text, L"main") ? MAIN : n > 0 && n <= 64 ? n : (ok = 0, AUTO);
    GetPrivateProfileStringW(part, L"corner", L"top-right", text, 128, path);
    to->at_left = is_text(text, L"top-left") || is_text(text, L"bottom-left");
    to->at_bottom = is_text(text, L"bottom-left") || is_text(text, L"bottom-right");
    if (!to->at_left && !to->at_bottom && !is_text(text, L"top-right")) ok = 0;
    GetPrivateProfileStringW(part, L"rows", ALL_ROWS, text, 128, path);
    if (!plan_rows(text)) { ok = 0; if (!plan.count) plan_rows(ALL_ROWS); }
    if (!ok) log_line("A setting in resource-widget.ini was not understood", 0);
}

/* The entry that starts the widget at sign-in: wanted 1 writes it (again, in case the exe moved), 0 removes it, and
   anything else only looks. Returns whether there is one now. */
API int start_entry(const WCHAR *name, const WCHAR *exe, int wanted) {
    static const WCHAR key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    WCHAR command[MAX_PATH + 16];
    if (wanted == 0) RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
    if (wanted == 1) {
        int n = wsprintfW(command, L"\"%s\"", exe);
        long rc = RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, command, (n + 1) * sizeof(WCHAR));
        if (rc) log_line("Could not set the start with Windows", rc);
    }
    return !RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, NULL, NULL, NULL);
}

/* The time of the last change, 0 without a file. */
static UINT64 changed_at(const WCHAR *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) return 0;
    return (UINT64)info.ftLastWriteTime.dwHighDateTime << 32 | info.ftLastWriteTime.dwLowDateTime;
}

/* The panel's scale and place on a monitor: the monitor's own scaling unless set, smaller if it would not fit. */
API int place_panel(const Settings *s, const RECT *work, int dpi, POINT *at) {
    int w = work->right - work->left, h = work->bottom - work->top;
    int percent = s->scale ? s->scale : (dpi * 100 + 48) / 96;
    percent = min(percent, min(w * 100 / (WIDTH + 20), h * 100 / (plan.height + 20)));
    percent = max(percent, 50);
    int width = (WIDTH * percent + 50) / 100, height = (plan.height * percent + 50) / 100;
    int x = min(s->margin_x * percent / 100, max(w - width, 0)), y = min(s->margin_y * percent / 100, max(h - height, 0));
    at->x = s->at_left ? work->left + x : work->right - width - x;
    at->y = s->at_bottom ? work->bottom - height - y : work->top + y;
    return percent;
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

static struct { HWND hwnd; Surface image; POINT at; int scale, repaint; } panel = {.repaint = 1};
static struct { HWND hwnd, owner; Surface image; POINT at; int scale, stale; } strip;
static struct { int due, age, ok, used; RECT area; } icons;
static struct { POINT at; int scale, monitor_age, taskbar_age; HWND taskbar; } layout;
static UINT shell_hook, quit_message;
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
    } else if (msg == quit_message && quit_message) {
        log_line("Stopped by the user", 0);
        ExitProcess(0);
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
    panel.hwnd = CreateWindowExW(STYLES, L"ResourceWidget", L"Resource widget", WS_POPUP, 0, 0, 1, 1, desktop,
                                 NULL, NULL, NULL);
    if (!check(F_WINDOW, panel.hwnd != NULL, "Creating a window failed", GetLastError())) return 0;
    RegisterShellHookWindow(panel.hwnd);
    panel.repaint = 1;
    icons.due = 2;
    layout.taskbar_age = 0;
    SetWindowPos(panel.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return 1;
}

typedef struct { HMONITOR handle; RECT r; int main; } Monitor;
typedef struct { Monitor list[16]; int count; } Monitors;

static BOOL CALLBACK each_monitor(HMONITOR monitor, HDC dc, RECT *r, LPARAM to) {
    Monitors *all = (Monitors *)to;
    Monitor m = {monitor, *r, !r->left && !r->top};  /* the main one starts at 0, 0 by definition */
    int i = all->count;
    if (i == 16) return FALSE;
    for (; i && (all->list[i - 1].r.left > r->left || (all->list[i - 1].r.left == r->left && all->list[i - 1].r.top > r->top)); i--)
        all->list[i] = all->list[i - 1];
    all->list[i] = m;
    all->count++;
    return TRUE;
}

/* The monitor for the panel among those sorted from the left. auto: a portrait one, which has room to spare, else the
   main one. A number that is not there (unplugged) also gives the main one. */
API int choose_monitor(const Monitors *all, int wanted) {
    int main = 0;
    for (int i = 0; i < all->count; i++) if (all->list[i].main) main = i;
    if (wanted > 0) return wanted <= all->count ? wanted - 1 : main;
    if (wanted == AUTO)
        for (int i = 0; i < all->count; i++)
            if (all->list[i].r.bottom - all->list[i].r.top > all->list[i].r.right - all->list[i].r.left) return i;
    return main;
}

static int find_place(void) {
    Monitors all = {0};
    MONITORINFO info = {sizeof info};
    UINT dpi = 96, dpi_y;
    EnumDisplayMonitors(NULL, NULL, each_monitor, (LPARAM)&all);
    if (!all.count) return 0;
    HMONITOR chosen = all.list[choose_monitor(&all, set.monitor)].handle;
    if (!GetMonitorInfoW(chosen, &info)) return 0;
    GetDpiForMonitor(chosen, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
    return place_panel(&set, &info.rcWork, dpi, &layout.at);
}

/* A horizontal taskbar with two rows? Sets the scale to that taskbar's. */
static int fits_strip(HWND tb, RECT *r) {
    if (!GetWindowRect(tb, r)) return 0;
    scale = max((int)GetDpiForWindow(tb), 96) * 100 / 96;
    return r->bottom - r->top >= S(TWO_ROW_TASKBAR) && r->right - r->left > r->bottom - r->top;
}

/* Looking through all windows takes 1.1 million cycles, checking a known one 10 thousand. */
static HWND two_row_taskbar(RECT *r) {
    if (layout.taskbar && fits_strip(layout.taskbar, r)) return layout.taskbar;
    if (!layout.taskbar && layout.taskbar_age && --layout.taskbar_age) return NULL;
    layout.taskbar_age = RECHECK_TICKS;
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    if (tb && fits_strip(tb, r)) return layout.taskbar = tb;
    tb = NULL;
    while ((tb = FindWindowExW(NULL, tb, L"Shell_SecondaryTrayWnd", NULL)) && !fits_strip(tb, r)) ;
    return layout.taskbar = tb;
}

/* The window with the app icons sits one level deeper on the main taskbar than on the others. */
API HWND icon_window(HWND tb) {
    HWND in = FindWindowExW(tb, NULL, L"WorkerW", NULL), bands = FindWindowExW(tb, NULL, L"ReBarWindow32", NULL);
    if (bands) in = FindWindowExW(bands, NULL, L"MSTaskSwWClass", NULL);
    return in ? FindWindowExW(in, NULL, L"MSTaskListWClass", NULL) : NULL;
}

/* Finds how far app icons reach into the lower row. The taskbar paints them itself, so the strip is not in the
   picture (MSAA and UI Automation see no buttons on such taskbars). That costs Explorer about 2 ms, so it is asked
   when windows opened, closed or were activated, and every RECHECK_TICKS for what sends no message (pinning). */
API int read_icons(HWND tb) {
    HWND list = icon_window(tb);
    RECT area;
    if (!list || !GetWindowRect(list, &area)) {
        icons.ok = 0;
        return check(F_TASKBAR, 0, "Task list window not found", GetLastError());
    }
    if (icons.ok && !icons.due && ++icons.age < RECHECK_TICKS && EqualRect(&area, &icons.area)) return 1;
    /* PrintWindow waits for as long as the taskbar does not answer, and a frozen Explorer never does. Ask first, and
       until it answers go by where the icons were. */
    DWORD_PTR answer;
    if (!SendMessageTimeoutW(list, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, TASKBAR_WAIT_MS, &answer)) {
        icons.due = 1;
        check(F_TASKBAR, 0, "The taskbar does not respond", GetLastError());
        return icons.ok;
    }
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
    HWND tb = set.strip ? two_row_taskbar(&tb_rect) : NULL;
    if (!tb) {
        if (strip.hwnd) show(strip.hwnd, 0);
        return;
    }
    if (!strip_window(tb)) return;
    HWND tray = FindWindowExW(tb, NULL, L"TrayNotifyWnd", NULL);
    /* If the icons cannot be read, show nothing over them. */
    if (!read_icons(tb) || !tray || !GetWindowRect(tray, &tray_rect)) { show(strip.hwnd, 0); return; }
    /* The icons start after the Start button; those wrapped to the lower row push the strip along. */
    POINT at = {icons.area.left + icons.used + S(STRIP_PAD), tb_rect.bottom - S(STRIP_HEIGHT) - S(2)};
    int width = tray_rect.left - S(STRIP_PAD) - at.x;
    if (!fit(width)) { show(strip.hwnd, 0); return; }
    static StripView v;
    strip_view(&v, r, width);
    if (strip.stale || scale != strip.scale || at.x != strip.at.x || at.y != strip.at.y || memcmp(&v, &strip_shown, sizeof v)) {
        strip.stale = 1;
        if (check(F_PAINT, surface_make(&strip.image, width, S(STRIP_HEIGHT)), "No memory for a picture", GetLastError())) {
            draw_strip(&v, strip.image.px);
            strip.stale = !paint(strip.hwnd, &strip.image, at, NULL);
        }
        if (strip.stale) { show(strip.hwnd, 0); return; }
        strip_shown = v;
        strip.at = at;
        strip.scale = scale;
    }
    stack_strip();
    show(strip.hwnd, 1);
}

static void tick_panel(const Readings *r) {
    if (set.panel && --layout.monitor_age < 0) {
        layout.monitor_age = RECHECK_TICKS;
        layout.scale = find_place();
    }
    if (!show(panel.hwnd, layout.scale > 0)) return;
    scale = layout.scale;
    RECT dirty = {0, 0, S(WIDTH), 0};
    POINT at = layout.at;
    if (!panel.image.bitmap || scale != panel.scale || at.x != panel.at.x || at.y != panel.at.y) panel.repaint = 1;
    if (!check(F_PAINT, surface_make(&panel.image, S(WIDTH), S(plan.height)), "No memory for a picture", GetLastError())) return;
    static AppList apps;
    static UINT32 apps_size = 0x100000;
    static int apps_age;
    if (plan.apps && --apps_age < 0) { read_apps(&apps, &apps_size); apps_age = RECHECK_TICKS - 1; }
    draw_panel(r, &apps, panel.image.px, panel.repaint, (int *)&dirty.top, (int *)&dirty.bottom);
    if (dirty.top < dirty.bottom) panel.repaint = !paint(panel.hwnd, &panel.image, at, panel.repaint ? NULL : &dirty);
    panel.at = at;
    panel.scale = scale;
}

/* Reads the settings file at the start and whenever it was saved. */
static void follow_settings(void) {
    static UINT64 read_at = 1;
    UINT64 now = changed_at(ini_path);
    if (now == read_at) return;
    read_at = now;
    read_settings(&set, ini_path);
    if (set.start >= 0) start_entry(L"ResourceWidget", exe_path, set.start);
    if (!set.panel) layout.scale = 0;
    layout.monitor_age = layout.taskbar_age = 0;
    panel.repaint = strip.stale = 1;
}

static void tick(void) {
    static unsigned count;
    follow_settings();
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
API void test_scale(int percent) { scale = percent; }
API int test_height(void) { return S(plan.height); }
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
/* "C:\folder\name.exe" -> "C:\folder\name.ini"; empty if the path is too long. */
static void beside(WCHAR *to, const WCHAR *exe, const WCHAR *extension) {
    int n = lstrlenW(exe);
    to[0] = 0;
    if (n > 4 && n < MAX_PATH - 1) { lstrcpyW(to, exe); lstrcpyW(to + n - 4, extension); }
}

/* The first start: makes the settings file and asks the one question worth asking. */
static void first_start(void) {
    HRSRC found = FindResourceW(NULL, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(10));  /* 10: RT_RCDATA */
    HANDLE f = CreateFileW(ini_path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    DWORD written;
    if (f == INVALID_HANDLE_VALUE) { log_line("Could not make resource-widget.ini", GetLastError()); return; }
    if (found) WriteFile(f, LockResource(LoadResource(NULL, found)), SizeofResource(NULL, found), &written, NULL);
    CloseHandle(f);
    if (start_entry(L"ResourceWidget", exe_path, -1)
        || MessageBoxW(NULL, L"The widget will now appear on your desktop, behind your windows.\n\n"
                       L"Start it with Windows from now on?\n\n"
                       L"To change its settings or stop it, open resource-widget.exe again.",
                       L"Resource widget", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND | MB_SYSTEMMODAL) == IDYES)
        WritePrivateProfileStringW(L"widget", L"start_with_windows", L"1", ini_path);
}

/* The exe was opened while the widget runs. */
static void second_start(void) {
    HWND running = FindWindowW(L"ResourceWidget", NULL);
    int answer = MessageBoxW(NULL, L"The widget is running.\n\n"
                             L"Yes: open its settings. Changes show up as soon as you save the file.\n"
                             L"No: stop the widget.", L"Resource widget", MB_YESNOCANCEL | MB_SETFOREGROUND | MB_SYSTEMMODAL);
    if (answer == IDNO && running) PostMessageW(running, RegisterWindowMessageW(L"ResourceWidget.Quit"), 0, 0);
    if (answer != IDYES) return;
    /* The running one may be another copy, with its settings in another folder. */
    DWORD process = 0, size = MAX_PATH;
    GetWindowThreadProcessId(running, &process);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
    if (h && QueryFullProcessImageNameW(h, 0, exe_path, &size)) beside(ini_path, exe_path, L".ini");
    static WCHAR command[2 * MAX_PATH + 32];
    STARTUPINFOW how = {sizeof how};
    PROCESS_INFORMATION started;
    GetWindowsDirectoryW(command, MAX_PATH);
    lstrcatW(command, L"\\notepad.exe \"");
    lstrcatW(command, ini_path);
    lstrcatW(command, L"\"");
    CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &how, &started);
}

void __stdcall start(void) {
    CreateMutexW(NULL, FALSE, L"ResourceWidget.SingleInstance");
    int running = GetLastError() == ERROR_ALREADY_EXISTS;
    DWORD n = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (n >= MAX_PATH) exe_path[0] = 0;
    beside(ini_path, exe_path, L".ini");
    beside(log_path, exe_path, L".log");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (running) { second_start(); ExitProcess(0); }
    if (ini_path[0] && !changed_at(ini_path)) first_start();
    ImmDisableIME((DWORD)-1);  /* no text input here, so no input-method windows */
    if (!register_classes()) { log_line("Stopped: no window class", GetLastError()); ExitProcess(1); }
    shell_hook = RegisterWindowMessageW(L"SHELLHOOK");
    quit_message = RegisterWindowMessageW(L"ResourceWidget.Quit");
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
