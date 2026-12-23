# desk-oled

**A face for my AI agent.** A cheap ESP8266 board with a 0.96" OLED sits on my desk and
shows what my always-on Claude Code agent is doing right now: animated eyes that
react to its state, plus a status line saying what it is doing: "ищу в интернете"
(searching the web), "правлю код" (editing code), or the short description of the
shell command it is running.

![desk-oled showing the agent reading a message and writing a README](docs/desk-oled.gif)

*The agent is busy building the [vocal-range](https://github.com/ighouliyev/vocal-range) repo; the eyes widen when a message arrives.*

## How it works

```
Claude Code hooks ──> status-hook ──> status.json ──> Caddy (Bearer token) ──HTTPS──> ESP8266 + SSD1306
 (on the server)        (Python)       events.txt        behind Cloudflare Tunnel        polls every 2 s
                                       summary.txt
```

- **`hook/status-hook`** runs on four Claude Code hook events (`SessionStart`,
  `UserPromptSubmit`, `PreToolUse`, `Stop`) and writes a tiny JSON:
  `{state: listening|working|idle, text, ts}`. It shows only tool names and the short
  human description of a shell command, never the command itself, and it can never
  fail or block the agent: every error is swallowed and it always exits 0.
- **`server/`**: a 20-line Caddyfile serves the files only with the right bearer token.
  I publish it through a Cloudflare Tunnel, so nothing is exposed on my home router.
- **`firmware/`**: the ESP8266 polls over TLS. Certificates are checked against
  pinned root CAs (`certs.h`), not the usual `setInsecure()`.

## The face

| Agent state | Eyes |
|---|---|
| a message just arrived | wide open |
| running a tool | focused |
| idle 10 min / 30 min | sleepy / asleep |
| server unreachable | sad |
| turn finished | happy for a moment |

Short states can be shorter than the poll interval, so the server keeps the last
8 events and the display replays the ones it missed.

The FLASH button works as an input:
- **tap** tickles it (hearts, winks, squints; tap it six times and it gets angry);
- **double tap** opens a log of recent actions;
- **hold** opens a summary page (next reminders, server health, exchange rate,
  any text you put into `summary.txt`).

The UI text is Russian (u8g2 Cyrillic fonts) and is easy to translate.

## Robustness

It runs on a desk 24/7 on flaky home Wi-Fi, so most of the commit history is about
staying alive:
- Wi-Fi setup goes through a WiFiManager captive portal ("OLED-setup") that opens
  when the saved network cannot be found.
- A lost network is re-joined actively instead of waited for.
- A wedged TLS connection is torn down and rebuilt, instead of showing `http -2` forever.
- Failed TLS handshakes release their buffers, which matters on an 80 KB-RAM chip.
- Button presses are caught by an interrupt, so taps are not lost while the loop
  blocks on a request.

## Hardware

- ESP8266 "0.96 OLED module" (SSD1306 128×64 on SDA=GPIO14, SCL=GPIO12, CH340 USB);
  any ESP8266 + I²C SSD1306 works if you change the pins.
- USB power. Nothing else.

## Build

```sh
cp firmware/desk_oled/secrets.h.example firmware/desk_oled/secrets.h   # host + token
arduino-cli compile -b esp8266:esp8266:nodemcuv2 --output-dir build firmware/desk_oled
esptool.py --port /dev/ttyUSB0 --baud 460800 write_flash 0x0 build/desk_oled.ino.bin
```

Libraries: U8g2, WiFiManager (tzapu). The compiled `.bin` contains your token:
delete it after flashing.

Server side:

```sh
cd server && echo "DESK_TOKEN=$(openssl rand -hex 32)" > caddy.env && chmod 600 caddy.env && ./run.sh
```

Then point the four hooks in your Claude Code `settings.json` at `hook/status-hook`
(see `hook/settings.example.json`).

## License

MIT
