# resource-widget

A very small system monitor for Windows 11: a panel on the wallpaper, and a strip in the empty half of a two-row taskbar if you have one. It's one 47 KB program written in C, with no installer, no runtime and no admin rights.

<img src="docs/panel.png" width="435" alt="Dark panel with GPU, VRAM, CPU, RAM, disk and network readings, each with a small graph">

You choose the monitor, corner, size and rows. This one has `rows=cpu ram apps`:

<img src="docs/panel-small.png" width="435" alt="A shorter panel with only CPU, RAM and the list of apps">

The strip sits under the app icons:

![Taskbar strip with GPU, VRAM, CPU, RAM and network readings](docs/strip.png)

When icons wrap into the lower row, it moves over and drops the readings that no longer fit:

![The same strip pushed right by five icons, without the network speeds](docs/strip-crowded.png)

The pictures show sample data.

## What it shows

- GPU load, temperature and memory, for any brand. Power draw is NVIDIA only
- CPU load and clock speed
- RAM, with the four apps using the most
- Disk activity and free space on the Windows drive
- Network speed, counting physical adapters only, so VPN traffic isn't counted twice

Everything refreshes every 2 seconds. The graphs cover a bit over two minutes. Clicks go through both parts, the panel stays behind other windows, and whatever covers the taskbar covers the strip.

## Build

You need the [Visual C++ build tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) with a Windows SDK.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
.\resource-widget.exe
```

Add `-Test` to run the tests as well. They need Python, but no packages.

To start it when you sign in, run this in the same folder:

```powershell
Set-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Run ResourceWidget "`"$PWD\resource-widget.exe`""
```

To remove it:

```powershell
Remove-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Run ResourceWidget
Stop-Process -Name resource-widget
```

It sends nothing over the network. It writes one log file next to the exe, with a line when it starts and when a reading fails.

## Settings

It works without any. To change something, copy [`resource-widget.example.ini`](resource-widget.example.ini) to `resource-widget.ini` next to the exe, edit it and restart the widget.

| Setting | Default | |
|---|---|---|
| `panel`, `strip` | `1` | `0` hides that part |
| `monitor` | `auto` | `auto` takes a portrait monitor if there is one, otherwise the main one. Or `main`, or a number counted from the left |
| `corner` | `top-right` | Or `top-left`, `bottom-left`, `bottom-right` |
| `margin_x`, `margin_y` | `50`, `60` | Distance from that corner |
| `scale` | `0` | Size in percent. `0` follows the display scaling |
| `rows` | `gpu vram cpu ram apps disk network` | What the panel shows, in this order |

If the panel wouldn't fit the screen, it shrinks until it does.

## The strip

The strip needs a horizontal taskbar with two rows. The normal Windows 11 taskbar has only one, so there you get just the panel. [StartAllBack](https://www.startallback.com/) can add the second row.

## Performance

It uses between 0.1 and 0.2% of one CPU core and about 7 MB of RAM. With an NVIDIA card its private memory is about 24 MB, of which about 20 MB belongs to NVIDIA's own library.

- `GetIfTable2` can take 80 ms or more per call. The widget finds the adapters without statistics, then asks for one adapter at a time.
- PDH, the usual way to read CPU counters, cost about 1 ms per call and failed whenever a 32-bit counter wrapped. The widget reads the same counters directly.
- Each letter is drawn once and kept. After that it only redraws rows that changed.

## Known limits

- Tested on Windows 11 with an NVIDIA card. The readings for other cards come from Windows and were checked against NVIDIA's own numbers, but not on an AMD or Intel card.
- With built-in graphics, VRAM means the RAM they share.
- The strip was only tested on the taskbar of a second monitor, not on the main one.
- Scaling was checked in drawn pictures from 100% to 300%, but on a real screen only at 100%.
- Unplugging a monitor, and sleep and wake, are untested.

## Files

- `src/resource-widget.c`: the whole program
- `resource-widget.example.ini`: the settings with their defaults
- `tests/test_widget.py`: the tests

## License

[MIT](LICENSE). Not affiliated with Microsoft, NVIDIA or StartAllBack.
