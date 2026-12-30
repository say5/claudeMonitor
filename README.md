# claudeMonitor

A small desk display for [Claude Code](https://code.claude.com): which sessions are
working, done or waiting for you, on any number of computers and sandboxes. It also
shows usage limits per subscription, today's totals, a clock and the weather.

![Screens](docs/screens.png)

Runs on the Freenove FNK0112H Mini TV (ESP32, 1.54" 240x240 ST7789, one touch button).

## How it works

Claude Code hooks send small signed updates over Wi-Fi to the display, which does all
the tracking itself. No computer has to act as a server.

| Path | What |
|---|---|
| `firmware/` | PlatformIO project. `hub.h` tracks sessions, `network.h` does Wi-Fi and HTTP, `weather.h` the forecast, `settings.h` rotation and dimming |
| `host/claude_monitor.py` | The Claude Code hook, its installer, and an optional USB mode |
| `host/setup_sandboxes.py` | Installs the hook in Docker sandboxes (`sbx`) |

## Flash the display

Needs `pip install platformio esptool pyserial`. Back up the original firmware first:

```bash
mkdir -p backup
esptool --port /dev/ttyUSB0 --baud 460800 read-flash 0 0x400000 backup/original-4MB.bin
```

Then build and flash. The first upload also replaces the bootloader and partition table:

```bash
cd firmware
pio run -e monitor -t upload --upload-port /dev/ttyUSB0
```

Scan the QR code on the screen to connect it to your Wi-Fi (2.4 GHz only), and reserve
its address in your router. To restore the original firmware:

```bash
esptool --port /dev/ttyUSB0 --baud 460800 write-flash 0 backup/original-4MB.bin
```

## Connect Claude Code

The address and key are on the display's Wi-Fi screen.

For Claude Code running directly on a computer:

```bash
python3 host/claude_monitor.py install --url http://DISPLAY --key KEY --account work --host laptop
```

In all running Docker sandboxes, from the host:

```bash
sbx policy allow network DISPLAY:80
python3 host/setup_sandboxes.py --url http://DISPLAY --account work
```

Both can be used on the same computer. After the sandbox setup, `install` reuses its
address and key: `python3 host/claude_monitor.py install --account work`

Several accounts on one computer: run `install` once per config folder. If you switch by
token instead, set `CLAUDE_MONITOR_ACCOUNT` next to it.

```bash
python3 host/claude_monitor.py install --account work
python3 host/claude_monitor.py install --account personal --config-dir ~/.claude-personal
```

Restart Claude Code afterwards. Existing hooks and status lines are kept, and the
original settings are saved next to them as `settings.json.claude-monitor.bak`.

Weather: `python3 host/claude_monitor.py weather CITY`

Screen: `python3 host/claude_monitor.py settings --rotate 15 --night 22-7 --night-level 10`.
After a minute without a tap it changes screens by itself (`--rotate 0` turns that off).
It dims at night, except for alerts and for 20 seconds after a touch.

Remove an old account from the usage screen: `python3 host/claude_monitor.py forget NAME`

Update the firmware over Wi-Fi:

```bash
cd firmware && pio run -e monitor && cd ..
python3 host/claude_monitor.py update firmware/.pio/build/monitor/firmware.bin
```

USB instead of Wi-Fi: install without `--url`, then keep
`python3 host/claude_monitor.py run` running.

## Button

- Tap: next screen
- Hold: dismiss a "needs you" alert
- Hold 6 seconds on the Wi-Fi screen: set up Wi-Fi again

## Privacy and security

- Sent: project folder name, state, model, context, cost, usage limits, and a short line
  on the current tool (file name, command or question). Likely secrets are masked, but
  that cannot catch everything. `--private` leaves the short line out.
- Updates are signed with the key but not encrypted: others on your network could read them.
- The display's flash is not encrypted. Someone holding it could read the Wi-Fi password
  and the key. It never holds a Claude login or token.
- Weather comes from Open-Meteo, which receives the city and its coordinates.

## Tests

```bash
cd host && python3 -m unittest          # needs pyserial
```

`firmware/test/emulator.py` runs the `shots` build in
[Espressif's QEMU](https://github.com/espressif/qemu), checks the tracking and renders
every screen. The emulator has no Wi-Fi.
