# resource-widget

A very small system monitor for Windows 11: a panel on the wallpaper and a strip in the empty half of a two-row taskbar. It's one 60 KB program written in C, with no installer and no runtime.

<img src="docs/panel.png" width="435" alt="Dark panel with GPU, VRAM, CPU, RAM, disk and network readings, each with a small graph">

The strip sits under the app icons:

![Taskbar strip with GPU, VRAM, CPU, RAM and network readings](docs/strip.png)

When icons wrap into the lower row, it moves over and drops the readings that no longer fit:

![The same strip pushed right by five icons, without the network speeds](docs/strip-crowded.png)

The pictures show sample data.

## What it shows

- GPU load, temperature, power and VRAM (NVIDIA only)
- CPU load and clock speed
- RAM, with the four apps using the most
- Disk activity and free space on the Windows drive
- Network speed, counting physical adapters only, so VPN traffic isn't counted twice

Everything refreshes every 2 seconds. The graphs cover a bit over two minutes. Clicks go through both parts, the panel stays behind other windows, and whatever covers the taskbar covers the strip.

## Performance

The first version was in Python. The C version has the same look, plus the list of apps and the disk row.

| | Python | C |
|---|---|---|
| CPU, share of one core | 0.47–0.65% | 0.13% |
| CPU cycles per second | 26–29 million | 6 million |
| RAM in use | 56 MB | 6.6 MB |
| Private memory | 41–43 MB | 23.7 MB |

Measured under full CPU load, so the CPU shares are rough. The cycle counts vary by about 10%. The list of apps takes over half of the C version's CPU time, and about 20 MB of its private memory belongs to NVIDIA's own library.

Most of the savings came from three changes:

- `GetIfTable2` can take 80 ms or more per call. The widget finds the adapters without statistics, then asks for one adapter at a time.
- PDH, the usual way to read CPU counters, cost about 1 ms per call and failed whenever a 32-bit counter wrapped. The widget reads the same counters directly.
- Glyphs, colours and curves are drawn at build time. At run time it only copies pixels, and only for rows that changed.

## Requirements

- Windows 11, 64-bit. Only tested at 100% display scaling.
- A portrait monitor. Without one the panel stays hidden. To change that, edit `each_monitor` in `src/resource-widget.c`.
- For the strip, a two-row taskbar on that monitor, which must not be the main one. The normal Windows 11 taskbar has no second row; [StartAllBack](https://www.startallback.com/) adds one.
- An NVIDIA card for GPU and VRAM. Without one they say "unavailable".

Unplugging the monitor and sleep and wake are untested.

## Build

There's no ready-made exe. The letters come from Segoe UI Variable, a Microsoft font that can't be passed on here, so the build takes them from your own Windows.

You need Python with Pillow, and the [Visual C++ build tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) with a Windows SDK.

```powershell
pip install pillow
powershell -ExecutionPolicy Bypass -File build.ps1
.\resource-widget.exe
```

The build runs the tests and only gives you the exe if they pass. They compare the drawing with the Python version pixel by pixel and read real hardware, so they need an NVIDIA card.

To start it when you sign in, run this in the same folder:

```powershell
Set-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Run ResourceWidget "`"$PWD\resource-widget.exe`""
```

To remove it:

```powershell
Remove-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Run ResourceWidget
Stop-Process -Name resource-widget
```

It doesn't need admin rights and sends nothing over the network. It writes one log file next to the exe, with a line when it starts and when a reading fails.

## Files

- `src/resource-widget.c`: the whole program
- `src/gen.py`: draws the glyphs and shapes into a C header
- `tests/test_widget.py`: the tests
- `tests/python_version.py`: the original Python widget, kept as the reference for the look

## License

[MIT](LICENSE). Not affiliated with Microsoft, NVIDIA or StartAllBack.
