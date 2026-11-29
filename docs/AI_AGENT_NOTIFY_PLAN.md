# AI agent notification over USB — Plan v0.1

When the board is plugged into a computer (macOS, Windows, Linux) it shows up as a USB CDC serial port. A coding agent (Claude Code, opencode, …) sends it a short message when it needs the user: a permission prompt, a question, or "done, waiting for input". The board then:

1. Opens a **Confirmation page** (an overlay above whichever page is showing).
2. Plays `/sdcard/ai_agent_confirmation.wav` (stored on the SD card; nothing is embedded in flash).

Branch: `feature/ai-agent-notification`.

---

## 1. USB transport

### 1.1 Options

| | A. Built-in USB-Serial/JTAG (USJ) | B. TinyUSB CDC-ACM (USB-OTG) |
|---|---|---|
| Driver | `driver/usb_serial_jtag.h` (IDF built in) | `espressif/esp_tinyusb` (managed component) |
| Host drivers | none needed on any OS (standard CDC-ACM) | none needed (standard CDC-ACM) |
| `idf.py flash monitor` | keeps working, no BOOT button | USJ is gone while the app runs: flashing needs BOOT+RST (or a 1200-baud reset hook) |
| Logs | already the secondary console (`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`), so logs share the port | logs can go to a second CDC interface |
| USB descriptor | fixed: `303A:1001`, "USB JTAG/serial debug unit" | custom VID/PID and product string ("e-Paper Agent Notifier") |
| DTR/RTS reset | **opening the port with RTS asserted and DTR deasserted resets the chip** (that is the esptool auto-reset path) | no hardware reset on control lines |
| Code / flash cost | small | +~30–40 KB, more config |

### 1.2 Decision: start with A (USJ)

- Nothing changes for the existing flash/monitor workflow.
- The host script opens the port with DTR and RTS both deasserted, which avoids the reset (see 7).
- Logs and protocol share one port. The protocol copes with that: the device prefixes every protocol line with `@AN `, and the host ignores everything else.
- B stays available as a later phase if the shared port or the fixed descriptor becomes a problem. The transport sits behind `usb_link_*`, so switching does not touch the UI or audio code.

Limitation: only one program can have the port open. While `idf.py monitor` is running, the notifier script cannot connect. That is fine for daily use; it only matters during development.

---

## 2. Wire protocol

UTF-8 text, one JSON object per line, `\n` terminated, at most **512 bytes** per line. The device drops longer lines. Baud rate does not matter over USB CDC.

### 2.1 Host → device

```json
{"v":1,"t":"notify","id":"a1b2","agent":"claude","kind":"permission","title":"Bash","msg":"Run `rm -rf build`?","proj":"e-paper-recorder"}
{"v":1,"t":"clear","id":"a1b2"}
{"v":1,"t":"clear"}
{"v":1,"t":"ping"}
```

| Field | Req | Meaning |
|---|---|---|
| `t` | yes | `notify`, `clear`, `ping` |
| `id` | notify: yes | Opaque string, ≤ 16 chars. `clear` without `id` clears everything |
| `agent` | no | `claude`, `opencode`, or any short label (≤ 16 chars); shown in the header |
| `kind` | no | `permission` (needs approval), `question` (agent asked something), `idle` (finished, waiting; quiet badge only, see 3.3). Default `permission` |
| `title` | no | ≤ 24 chars, e.g. the tool name |
| `msg` | no | ≤ 160 chars; wrapped and truncated on screen |
| `proj` | no | ≤ 24 chars, usually the basename of the working directory |

The device truncates over-length fields instead of rejecting them. Non-ASCII text is replaced with `?` where the font has no glyph.

### 2.2 Device → host

Every line starts with `@AN ` so it can be told apart from `ESP_LOGx` output:

```
@AN {"t":"ack","id":"a1b2"}
@AN {"t":"pong","fw":"<git describe>","busy":"recording"}
@AN {"t":"dismissed","id":"a1b2"}
@AN {"t":"err","why":"parse"}
```

`dismissed` is informational. Hosts are not required to read it in v1.

---

## 3. Firmware

### 3.1 New component `components/usb_link`

- `usb_link_init()`: installs the USJ driver (`usb_serial_jtag_driver_install`, RX/TX ring buffers about 1 KB each) and starts the `usb_link` task.
- `usb_link` task: core 0, priority 3, stack 4 KB.
  - Blocking `usb_serial_jtag_read_bytes()` with a 1 s timeout; assembles lines in a static 512-byte buffer.
  - Parses with cJSON: `espressif/cjson` from the component manager (ESP-IDF 6.x no longer ships the `json` component).
  - Fills the agent notice in `app_state` (3.2) and posts `EVT_AGENT_NOTIFY` / `EVT_AGENT_CLEAR`.
  - Replies with `usb_link_send()` (`@AN ` + JSON + `\n`), non-blocking with a short timeout so a host that never reads cannot stall the task.
- `usb_link_connected()`: wraps `usb_serial_jtag_is_connected()` (true while the host sends SOF frames).
- Console: logs keep going through the secondary console. After the driver is installed, switch the VFS to it (`usb_serial_jtag_vfs_use_driver()`) so log writes and protocol writes do not race on the FIFO.
- `REQUIRES esp_driver_usb_serial_jtag app_state esp_timer`; `espressif/cjson` declared in the component's `idf_component.yml`.

### 3.2 `app_state`

Add to `app_event_type_t`: `EVT_AGENT_NOTIFY`, `EVT_AGENT_CLEAR`, `EVT_AGENT_DISMISS`.

Add to `app_snapshot_t` (written under the existing `begin()`/`commit()` lock):

```c
typedef enum { AGENT_PERMISSION = 0, AGENT_QUESTION, AGENT_IDLE } agent_kind_t;

typedef struct {
    bool active;
    agent_kind_t kind;
    char id[17];
    char agent[17];
    char title[25];
    char msg[161];
    char proj[25];
    uint8_t pending;     /* notices received while this one was showing */
    int hour, minute;    /* receive time, from RTC if valid */
} agent_notice_t;

typedef struct {
    agent_notice_t notice;   /* permission / question: overlay */
    bool idle_badge;         /* idle: badge on Home only */
    char idle_id[17];
    char idle_agent[17];
} agent_state_t;
```

One notice at a time: a new `permission`/`question` `notify` replaces the shown notice and increments `pending`, which the page shows as `+N`. An `idle` notify only sets `idle_badge` (and its id/agent); it never touches `notice` or `pending`. `clear` with a matching id (or no id) sets `active = false` and/or `idle_badge = false`. A new `permission`/`question` notice also clears the idle badge. Nothing times out on its own.

### 3.3 Confirmation page (`components/ui_bsp/custom/ui_pages.c`)

Overlay container built in `ui_pages_init()`, full 200x200, hidden by default, on top of every page. It is not part of the Home/Record/Files/Settings sequence, and the bottom bar is hidden while it shows.

```
+----------------------------+
| CLAUDE        12:41    +2  |   agent label, receive time, pending count
|----------------------------|
|  PERMISSION NEEDED         |   kind (MONTSERRAT_20)
|  Bash                      |   title
|  Run `rm -rf build`?       |   msg, wrapped, ≤ 4 lines (MONTSERRAT_16)
|                            |
|  e-paper-recorder          |   proj (MONTSERRAT_12)
|----------------------------|
|        [ DISMISS ]         |   200x48 hit box
+----------------------------+
```

- `ui_pages_poll()` already reads the snapshot on version changes. On `agent.active` going false→true, remember the current page and show the overlay. On true→false (Dismiss or a host `clear`), hide it and return to the remembered page.
- No timeout: the overlay stays until the user taps Dismiss or the host sends `clear` (the `UserPromptSubmit`/`PostToolUse` hooks, 4.2).
- Dismiss: `app_state` sets `active = false`, posts `EVT_AGENT_DISMISS`, and `usb_link` sends `dismissed`.
- Refresh: one partial refresh on show and one on hide, which falls under the normal full-refresh-every-N rule (SPEC 9). No timers and nothing animated.
- Any touch on the overlay counts as activity (`app_state_note_activity()`).
- No Allow/Deny buttons in v1: the user answers in the terminal. See 6.

**Idle badge** (`kind: idle`): no overlay, no sound. Home's status row shows a small inverted label with the agent name (e.g. `CLAUDE ✓`, MONTSERRAT_12). Only Home shows it; other pages are unchanged. One partial refresh when it appears and one when it goes; no refresh if Home is not showing (it is drawn next time Home opens). Removed by a host `clear` or by a new `permission`/`question` notice.

### 3.4 Sound (`components/user_app/user_app.cpp`)

**Source**: `/sdcard/ai_agent_confirmation.wav` only, already on the card. No copy is embedded in the firmware (no `EMBED_FILES`, no flash cost); swapping the file changes the sound without reflashing.

If the card is not mounted, or the file is missing or does not parse: the page still shows, no sound plays, the LED blinks 3×, and one `ESP_LOGW` is logged.

**Format**: any rate or channel count `wav_read_info` accepts (PCM 16-bit). Keep it short (≤ 2 s).

**Code changes**
- `storage_bsp`: make `wav_read_info` walk chunks instead of assuming the data starts at byte 44; the player seeks to the real data offset.
- `user_app`: play the chime through the existing file path in `player_task` (power rail, `audio_play_begin`, writes, `audio_play_end`), with a flag marking it as the chime so the interlock can tell it apart from a user file.
- New `play_chime()`, called from `app_task` on `EVT_AGENT_NOTIFY` for `permission`/`question` only (never `idle`); it checks the file exists before handing it to `player_task`.

**Interlock** (one codec, SPEC 6):

| State when the notice arrives | Page | Sound |
|---|---|---|
| `APP_IDLE` | show | play chime |
| `APP_PLAYING` (user file) | show | stop the user file, play chime, don't resume |
| `APP_PLAYING` (chime already) | update | skip |
| `APP_RECORDING` | show | **skip**: never touch a recording or stop it; the LED blinks 3× instead |

- Rate limit: at most one chime every 10 s, so an agent firing several notifications in a row does not repeat the sound.
- Volume: `settings()->volume`.
- New setting `agent_sound` (on/off, default on, stored in NVS) as a row on the Settings page.

### 3.5 Power and sleep

- `power_task`: do not auto-sleep while `usb_link_connected()` is true. Deep sleep drops USB, and the port would vanish from the host. On USB power the battery charges anyway.
- PM stays DFS only with light sleep off (current config), which USJ needs: it stops working in light sleep.
- Unplugged: behaves exactly as now. Notifications only exist while connected, so a USB wake source is not needed.

### 3.6 Config

- `sdkconfig.defaults`: no change for USJ. Keep `CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`.
- `main/user_config.h`: `AGENT_CHIME_MIN_INTERVAL_MS 10000`, `AGENT_SD_WAV_PATH "/sdcard/ai_agent_confirmation.wav"`, `USB_LINK_LINE_MAX 512`.

---

## 4. Host side (`tools/agent_notify/`)

### 4.1 `agent_notify.py`

Python 3.9+ and `pyserial`. One script for all three OSes.

```
agent_notify.py notify --agent claude --kind permission --title Bash --msg "..." [--proj X] [--id X]
agent_notify.py clear [--id X]
agent_notify.py ping
agent_notify.py claude-hook        # reads Claude Code hook JSON on stdin
```

- **Port discovery**: `serial.tools.list_ports`, matching VID:PID `303A:1001`. `--port` or `AGENT_NOTIFY_PORT` overrides it. Typical names: Linux `/dev/ttyACM*`, macOS `/dev/cu.usbmodem*`, Windows `COMn`.
- **Avoid resetting the board**: build `serial.Serial()` without a port, set `dtr = True` and `rts = False`, set `.port`, `open()`, then `dtr = False`. With both lines low before open, Linux still reset the chip: the OS raises both lines on open and pyserial applies DTR before RTS, which briefly gives RTS=1/DTR=0 (verified on hardware). Verify on all three OSes (7).
- **Never blocks the agent**: total timeout 1.5 s. A missing device, busy port or any error exits 0 silently (`-v` prints why).
- `id`: `sha1(session_id + message)[:8]` for hooks, random otherwise.
- Writes one line, waits up to 300 ms for `@AN {"t":"ack"…}`, skips non-`@AN` lines (logs), closes.
- Linux: the user must be in `dialout` (Fedora/Debian) or `uucp` (Arch) to open the port without sudo.

### 4.2 Claude Code

Hooks in `~/.claude/settings.json` (all projects) or `.claude/settings.json` (one project). Example in `tools/agent_notify/claude-settings.example.json`:

```json
{
  "hooks": {
    "Notification": [
      { "hooks": [ { "type": "command", "command": "python3 ~/bin/agent_notify.py claude-hook" } ] }
    ],
    "UserPromptSubmit": [
      { "hooks": [ { "type": "command", "command": "python3 ~/bin/agent_notify.py clear" } ] }
    ],
    "PostToolUse": [
      { "hooks": [ { "type": "command", "command": "python3 ~/bin/agent_notify.py clear" } ] }
    ]
  }
}
```

- `Notification` fires on permission prompts and on idle waiting for input. `claude-hook` maps its stdin JSON (`message`, `cwd`, `session_id`, and `notification_type` where present) to `kind`, `msg`, `proj`, `id`.
- `UserPromptSubmit` / `PostToolUse` → `clear`: once the user answers in the terminal, the board dismisses itself.
- Optional `Stop` hook → `notify --kind idle`, for a "finished" badge right away instead of after the idle delay. `claude-hook` maps idle-type `Notification`s to `kind: idle` too, so they stay quiet.
- Hook input fields and matcher names change between Claude Code releases; check them against the current hooks docs when implementing.

### 4.3 opencode

Plugin `tools/agent_notify/opencode-plugin.js`, installed to `~/.config/opencode/plugin/` or `.opencode/plugin/`. It subscribes to the permission-request and session-idle events and runs `agent_notify.py` (Bun `$` shell). Event names come from opencode's current plugin docs, checked when implementing.

### 4.4 Other agents

Anything that can run a shell command on "needs input" can call `agent_notify.py notify …`. Anything else can write the JSON line to the serial port directly.

---

## 5. Implementation steps

| # | Step | Done when |
|---|---|---|
| 1 | `usb_link` component: RX line assembly, `ping`→`pong`, logs still visible | `agent_notify.py ping` prints `pong` on Linux |
| 2 | `app_state` notice + events; `notify`/`clear` parsing with truncation | notices show up in the log |
| 3 | Confirmation overlay + Dismiss + return to the previous page; idle badge on Home | notify/clear/dismiss work from any page; `idle` shows only the badge |
| 4 | Chunk-walking WAV parse, `play_chime()` from the SD file, interlock, rate limit, missing-file fallback | chime plays when idle; recording is untouched; no card → LED blink only |
| 5 | `agent_sound` setting | toggling it mutes the chime |
| 6 | `power_task` inhibits sleep while connected | board stays awake with USB in, sleeps as before on battery |
| 7 | `agent_notify.py` + Claude Code hooks + opencode plugin | end to end on Linux |
| 8 | Test on macOS and Windows (DTR/RTS reset, port discovery) | no reset on open on any OS |
| 9 | SPEC update: new section, events, task table, memory budget | — |

---

## 6. Later (not in v1)

- **Answer from the device**: Allow/Deny buttons. The device sends `@AN {"t":"answer","id":..,"allow":true}` and a blocking Claude Code `PreToolUse`/`PermissionRequest` hook waits for it and returns the decision. Needs a long-lived host process that owns the port (a small daemon that hooks talk to over a local socket), because hooks are separate short-lived processes.
- Host daemon in general: holds the port open, queues notifications, lets several agents share the device.
- TinyUSB transport (option B) with a custom product string and a CDC interface just for logs.
- Notice history list (last 10) as its own page.

---

## 7. Risks and checks

| Risk | Mitigation / check |
|---|---|
| Opening the USJ port resets the chip (RTS/DTR) | Script deasserts both before `open()`. Test on Linux, macOS and Windows; Windows drivers may toggle the lines on open regardless. If they do, move to TinyUSB (B) |
| Log output mixed into the protocol stream | `@AN ` prefix on device replies; host ignores everything else. Host→device lines are JSON starting with `{`; the device ignores other input |
| A host that never reads fills the TX buffer and blocks log writes | TX writes with a timeout, a TX ring buffer, and `ack` only after a request |
| USJ and DFS | USJ runs from a fixed 48 MHz clock, so DFS is fine. Confirm that no RX is lost while the CPU is at 80 MHz |
| Codec contention with recording | Interlock table in 3.4: recordings are never interrupted |
| Notification spam | One notice slot with a `+N` counter, chime rate limit, partial refresh only on show/hide |
| Hook field names drift | `claude-hook` reads fields defensively and falls back to `kind=permission` with the raw message |
| Port busy (`idf.py monitor` open) | Script exits 0 silently; documented |

---

## 8. Decisions

1. Sound during a recording: skip it; the recording is never stopped (3.4).
2. Overlay has no timeout; it stays until Dismiss or a host `clear` (3.3).
3. `idle` notices are quiet: no overlay, no sound, a badge on Home (3.3).
