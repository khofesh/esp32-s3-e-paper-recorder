#!/usr/bin/env python3
"""Send AI agent notifications to the ESP32-S3 e-paper board over USB CDC.

example: python3 agent_notify.py -v notify --agent claude --kind permission --title Bash --msg 'Run `rm -rf build`? Testing the confirmation'

See docs/AI_AGENT_NOTIFY_PLAN.md. Never blocks the agent: any failure exits 0
(use -v to see why).
"""
import argparse
import hashlib
import json
import os
import re
import secrets
import sys
import time

VID, PID = 0x303A, 0x1001
TOTAL_TIMEOUT = 1.5
ACK_TIMEOUT = 0.3
LINE_MAX = 512

verbose = False


def log(*a):
    if verbose:
        print("agent_notify:", *a, file=sys.stderr)


def find_port(explicit):
    port = explicit or os.environ.get("AGENT_NOTIFY_PORT")
    if port:
        return port
    from serial.tools import list_ports
    for p in list_ports.comports():
        if p.vid == VID and p.pid == PID:
            return p.device
    return None


def open_port(port):
    import serial

    # RTS=1 with DTR=0 resets the chip (esptool auto-reset on USB-Serial/JTAG).
    # The OS raises both lines on open and pyserial then applies DTR before RTS,
    # so DTR stays high until RTS is low, then drops.
    s = serial.Serial()
    s.baudrate = 115200
    s.timeout = 0.05
    s.write_timeout = 0.5
    s.dtr = True
    s.rts = False
    s.port = port
    s.open()
    s.dtr = False
    return s


ACK_RE = re.compile(r"@AN (\{.*\})")


def send(obj, port=None, want=("ack",)):
    deadline = time.monotonic() + TOTAL_TIMEOUT
    line = json.dumps(obj, separators=(",", ":"), ensure_ascii=False)
    data = (line + "\n").encode("utf-8")
    if len(data) > LINE_MAX:
        # Device truncates fields anyway; shorten msg so the line fits.
        msg = obj.get("msg", "")
        while len(data) > LINE_MAX and msg:
            msg = msg[: max(0, len(msg) - 16)]
            obj["msg"] = msg
            data = (json.dumps(obj, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
    try:
        dev = find_port(port)
    except Exception as e:  # pyserial missing etc.
        log("port discovery failed:", e)
        return None
    if not dev:
        log("device not found")
        return None
    try:
        s = open_port(dev)
    except Exception as e:
        log("open", dev, "failed:", e)
        return None
    reply = None
    try:
        s.reset_input_buffer()
        s.write(b"\n" + data)
        s.flush()
        ack_deadline = min(deadline, time.monotonic() + ACK_TIMEOUT)
        buf = b""
        while time.monotonic() < ack_deadline:
            buf += s.read(256)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                m = ACK_RE.search(raw.decode("utf-8", "replace"))
                if not m:
                    continue
                try:
                    r = json.loads(m.group(1))
                except ValueError:
                    continue
                if r.get("t") in want or r.get("t") == "err":
                    reply = r
                    break
            if reply:
                break
    except Exception as e:
        log("io error:", e)
    finally:
        try:
            s.close()
        except Exception:
            pass
    log("reply:", reply)
    return reply


def clip(s, n):
    s = (s or "").strip()
    return s if len(s) <= n else s[: n - 1] + "~"


def notify(agent, kind, title, msg, proj, nid, port=None):
    obj = {"v": 1, "t": "notify", "id": clip(nid or secrets.token_hex(4), 16),
           "agent": clip(agent, 16), "kind": kind}
    if title:
        obj["title"] = clip(title, 24)
    if msg:
        obj["msg"] = clip(msg, 160)
    if proj:
        obj["proj"] = clip(proj, 24)
    return send(obj, port)


def clear(nid=None, port=None):
    obj = {"v": 1, "t": "clear"}
    if nid:
        obj["id"] = clip(nid, 16)
    return send(obj, port)


def hook_id(session, msg):
    return hashlib.sha1(((session or "") + (msg or "")).encode("utf-8")).hexdigest()[:8]


TOOL_RE = re.compile(r"permission to use (\S+)", re.I)
IDLE_TYPES = {"idle_prompt", "agent_completed"}
QUESTION_TYPES = {"elicitation_dialog", "elicitation_url_dialog", "agent_needs_input"}
IGNORE_TYPES = {"auth_success", "elicitation_complete", "elicitation_response",
                "quota_auto_resume_fired", "quota_auto_resume_stale", "quota_auto_resume_disabled"}


def claude_hook(port=None):
    """Map Claude Code hook stdin JSON to a notify/clear. Reads fields defensively."""
    try:
        data = json.load(sys.stdin)
        if not isinstance(data, dict):
            data = {}
    except Exception:
        data = {}
    event = data.get("hook_event_name", "Notification")
    session = data.get("session_id", "")
    proj = os.path.basename((data.get("cwd") or os.getcwd()).rstrip("/\\"))

    if event in ("UserPromptSubmit", "PostToolUse", "PostToolUseFailure", "SessionEnd"):
        return clear(None, port)
    if event == "Stop":
        msg = "Finished, waiting for input"
        return notify("claude", "idle", "", msg, proj, hook_id(session, "stop"), port)

    msg = data.get("message") or ""
    ntype = data.get("notification_type") or ""
    if ntype in IGNORE_TYPES:
        log("ignored notification_type", ntype)
        return None
    if ntype in IDLE_TYPES or (not ntype and re.search(r"waiting for (your )?input", msg, re.I)):
        kind = "idle"
    elif ntype in QUESTION_TYPES:
        kind = "question"
    else:
        kind = "permission"
    m = TOOL_RE.search(msg)
    title = m.group(1) if m else (data.get("title") or "")
    if title.lower() == "claude code":
        title = ""
    return notify("claude", kind, title, msg, proj, hook_id(session, msg), port)


def main():
    global verbose
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--port", help="serial port (default: auto, or $AGENT_NOTIFY_PORT)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    n = sub.add_parser("notify")
    n.add_argument("--agent", default="agent")
    n.add_argument("--kind", choices=["permission", "question", "idle"], default="permission")
    n.add_argument("--title", default="")
    n.add_argument("--msg", default="")
    n.add_argument("--proj", default=None)
    n.add_argument("--id", default=None)
    c = sub.add_parser("clear")
    c.add_argument("--id", default=None)
    sub.add_parser("ping")
    sub.add_parser("claude-hook")
    a = ap.parse_args()
    verbose = a.verbose

    try:
        if a.cmd == "notify":
            proj = a.proj if a.proj is not None else os.path.basename(os.getcwd())
            notify(a.agent, a.kind, a.title, a.msg, proj, a.id, a.port)
        elif a.cmd == "clear":
            clear(a.id, a.port)
        elif a.cmd == "ping":
            r = send({"v": 1, "t": "ping"}, a.port, want=("pong",))
            if r:
                print(json.dumps(r))
            else:
                print("no reply", file=sys.stderr)
        elif a.cmd == "claude-hook":
            claude_hook(a.port)
    except Exception as e:  # never fail the agent
        log("error:", e)
    return 0


if __name__ == "__main__":
    sys.exit(main())
