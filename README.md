# resource-widget

A very small system monitor for Windows 11: a panel on the wallpaper, and a strip in the empty half of a two-row taskbar if you have one. It's one 54 KB program written in C, with no installer, no runtime and no admin rights.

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

## Install

1. Download [resource-widget.exe](https://github.com/adriansliacky/resource-widget/releases/latest/download/resource-widget.exe) and put it in a folder where it can stay.
2. Open it. It asks once whether to start with Windows, and the panel appears on your desktop.

The program isn't signed, so Windows may say it protected your PC. If you trust it, choose **More info**, then **Run anyway**. Smart App Control, if it's on, can block it with no way around for a single app.

To change something or stop it, open the exe again. **Yes** opens the settings, **No** stops the widget.

To remove it, set `start_with_windows=0` and save, wait a few seconds, stop the widget and delete the folder.

It sends nothing over the network. Next to the exe it keeps its settings and a log, with a line when it starts or stops and when a reading fails.

## Let your AI agent set it up

If you use an AI agent that can run commands on your PC, paste this:

> Install and configure the resource widget from https://github.com/adriansliacky/resource-widget for me. Follow "Notes for agents" in its README. Ask me which monitor and corner I want, what it should show, and whether it should start with Windows.

<details>
<summary>Notes for agents</summary>

1. Download `https://github.com/adriansliacky/resource-widget/releases/latest/download/resource-widget.exe` to `%LOCALAPPDATA%\Programs\ResourceWidget\`. No admin rights are needed.
2. Before the first start, save [`resource-widget.example.ini`](https://raw.githubusercontent.com/adriansliacky/resource-widget/main/resource-widget.example.ini) in that folder as `resource-widget.ini`, with the user's choices. The comments in it explain every setting. If the file is there, the widget starts without asking anything.
3. Start it so that it outlives your shell: `explorer.exe "%LOCALAPPDATA%\Programs\ResourceWidget\resource-widget.exe"`.
4. Check `resource-widget.log` in the same folder. It should say `Started`, and it says so if a setting was not understood.
5. To change settings later, edit the ini file. The widget applies it within seconds, with no restart. Don't start the exe a second time: that opens a dialog for the user.
6. If Windows blocks the program, tell the user. Don't turn off any protection for it.

</details>

## Settings

The settings are in `resource-widget.ini`, next to the exe. Changes show up a few seconds after you save the file, and the comments in it explain each setting.

| Setting | Default | |
|---|---|---|
| `start_with_windows` | `0` | `1` starts it when you sign in |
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

## Build

You need the [Visual C++ build tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) with a Windows SDK.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

Add `-Test` to run the tests as well. They need Python, but no packages.

## Files

- `src/resource-widget.c`: the whole program
- `src/resource-widget.rc`, `src/resource-widget.manifest`: version details, and the settings file inside the exe
- `resource-widget.example.ini`: the settings with their defaults
- `tests/test_widget.py`: the tests

## License

[MIT](LICENSE). Not affiliated with Microsoft, NVIDIA or StartAllBack.
