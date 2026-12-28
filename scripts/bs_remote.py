#!/usr/bin/env python3
"""Inspect and drive a running Bambu Studio (requires a build with the local control socket).

  bs_remote.py ping                  is it running, which version and binary
  bs_remote.py state                 project, unsaved flag, tab, presets, plates and their objects, warnings
  bs_remote.py open PATH [--force] [--new]
                                     open a .3mf project, or add an .stl/.step/.obj to the current plate
                                     (--new: start a new project for the model first)
  bs_remote.py reload [--force]      reopen the current project from disk, keeping the camera and plate
                                     (open/reload refuse to drop unsaved changes unless --force)
  bs_remote.py save [PATH] [--force] save the project, optionally under a new name (--force: replace a file)

  bs_remote.py presets [printer|filament|process] [TEXT]
                                     selected presets, or the selectable ones of a type containing TEXT
  bs_remote.py set-preset printer|process NAME [--force]
  bs_remote.py set-preset filament[:SLOT] NAME [--force]
                                     select a preset by name or unique part of it (SLOT counts from 1)
  bs_remote.py settings [KEY ...]    key print settings, or the given ones
  bs_remote.py set KEY=VALUE ...     change process settings in the open project (as if typed in the GUI)

  bs_remote.py slice [PLATE]         slice a plate and wait: time, layers, filament, warnings, errors
  bs_remote.py result [PLATE]        the same report without slicing
  bs_remote.py export-gcode PATH [PLATE] [--force]
                                     write the sliced plate as .gcode.3mf

  bs_remote.py printers              your printers and others seen on the network
  bs_remote.py select-printer NAME   make Bambu Studio follow this printer (as in the Device tab)
  bs_remote.py status [NAME]         live job progress, temperatures and printer messages
  bs_remote.py ams [NAME]            AMS and external slots: material, color, remaining

  bs_remote.py print [PLATE] [--printer NAME] [--map SLOT=AMS,...]
                                     DRY RUN: Bambu Studio's own checks and filament mapping, nothing sent
                                     (--map 1=A2,2=Ext-R puts project filament 1 in A2, 2 on the external spool)
  bs_remote.py print ... --confirm [--accept-warnings]
                                     really start the print: opens the print dialog, sends if there are no
                                     errors, or warnings unless accepted

  bs_remote.py shot [PATH] [W H]     current camera as PNG (default ~/.cache/bs_view.png, 1600x1000)
  bs_remote.py view iso|iso_1|iso_2|iso_3|front|rear|left|right|top|bottom|topfront [PATH] [W H] [--plate]
                                     from a preset camera, fitted to the objects (--plate: to the whole plate)
                                     (rendered off screen: the window and its camera do not change)

  bs_remote.py dialog [BUTTON]       show the open dialog; BUTTON answers one that a command here ran into
                                     (never the user's own dialogs or a print confirmation)

Add --json to print the raw answer. --socket PATH or $BAMBU_REMOTE_SOCK picks another instance.
Exits 0 on success, 1 if refused or failed.
"""
import json
import os
import socket
import sys
import time

DEFAULT_SHOT = os.path.expanduser("~/.cache/bs_view.png")
NEEDS_ANSWER = -32001


class RemoteError(Exception):
    def __init__(self, error):
        super().__init__(error["message"])
        self.code = error["code"]
        self.data = error.get("data")


class Remote:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self.sock.connect(path)
        except OSError:
            sys.exit(f"Bambu Studio isn't listening on {path}. Start the local build from the desktop launcher "
                     "(~/source/BambuStudio/build/src/bambu-studio); the packaged /usr/bin/bambu-studio has no socket.")
        self.file = self.sock.makefile("rwb")
        self.next_id = 0

    def call(self, method, params=None, timeout=30):
        self.next_id += 1
        request = {"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params or {}, "timeout": timeout}
        self.sock.settimeout(timeout + 5)
        try:
            self.file.write(json.dumps(request).encode() + b"\n")
            self.file.flush()
            line = self.file.readline()
        except socket.timeout:
            sys.exit("Bambu Studio stopped answering")
        except OSError:
            line = b""
        if not line:
            sys.exit("Bambu Studio closed the connection")
        reply = json.loads(line)
        if "error" in reply:
            raise RemoteError(reply["error"])
        return reply["result"]


def socket_path():
    explicit = os.environ.get("BAMBU_REMOTE_SOCK")
    if explicit:
        return explicit
    folder = os.environ.get("XDG_RUNTIME_DIR")
    return f"{folder}/bambu-remote.sock" if folder else f"/tmp/bambu-remote-{os.getuid()}.sock"


# ---------------------------------------------------------------- output

def duration(seconds):
    minutes = round(seconds / 60)
    return f"{minutes // 60}h {minutes % 60:02d}m" if minutes >= 60 else f"{minutes}m" if minutes else f"{seconds}s"


def color(code):
    return code[:7] if len(code) == 9 and code.upper().endswith("FF") else code  # drop "opaque"


def show_dialog(dialog):
    print("dialog:", dialog["title"])
    for line in dialog["text"].splitlines():
        print("   ", line)
    print("  buttons:", ", ".join(dialog["buttons"]) or "(none)")


def show_messages(name, messages):
    for text in messages:
        print(f"{name}:", " ".join(text.split()))


def show_state(s):
    print("project:", s["project"], "(unsaved changes)" if s["unsaved"] else "")
    print("file:", s["path"] or "(never saved)")
    if s["gcode_only"]:
        print("mode: sliced preview only")
    print("tab:", s["tab"])
    print("printer:", s["printer"])
    print("process:", s["process"])
    for f in s["filaments"]:
        print(f"filament {f['slot']}: {f['preset']} {f['color']}")
    for kind, keys in s["modified"].items():
        if keys:
            print(f"modified {kind} settings:", ", ".join(keys))
    for p in s["plates"]:
        flags = [w for w, on in (("active", p["active"]), ("sliced" if p["sliced"] else "not sliced", True), ("locked", p["locked"])) if on]
        name = f" '{p['name']}'" if p["name"] else ""
        print(f"plate {p['plate']}{name}:", ", ".join(flags))
        for o in p["objects"]:
            copies = f" x{o['copies']}" if o["copies"] > 1 else ""
            hidden = "" if o["printable"] else " (not printable)"
            print(f"  {o['name']}{copies}  {' x '.join(f'{v:g}' for v in o['size'])} mm{hidden}")
    if s["slicing"]:
        print("slicing: in progress")
    show_messages("error", s["errors"])
    show_messages("warning", s["warnings"])
    if s["dialog"]:
        show_dialog(s["dialog"])


def show_slice(s):
    r = s["result"]
    if not r:
        print(f"plate {s['plate']}:", f"working, {s['percent']}%" if s["slicing"] else "not sliced")
    else:
        print(f"plate {s['plate']}: sliced", "" if r["ready_to_print"] else "(NOT printable)")
        print(f"time: {duration(r['seconds'])} (including {duration(r['prepare_seconds'])} preparation)")
        print("layers:", r["layers"])
        print(f"filament: {r['grams']:g} g, {r['meters']:g} m")
        for f in r["filaments"]:
            print(f"  {f['slot']}: {f['grams']:g} g, {f['meters']:g} m  {f['preset']}")
    warnings = dict.fromkeys((r["warnings"] if r else []) + s["warnings"])
    show_messages("error", s["errors"])
    show_messages("warning", warnings)


def show_printers(s):
    if not s["logged_in"]:
        print("not logged in to Bambu Cloud")
    if not s["printers"]:
        print("no printers")
    for p in s["printers"]:
        notes = [w for w, on in (("selected", p["selected"]), ("not yours", not p["yours"])) if on]
        print(f"{p['name']}: {p['model']}, {'online' if p['online'] else 'offline'}, {p['connection'] + ', ' if p['connection'] else ''}"
              f"ip {p['ip'] or '?'}, id {p['id']}" + (f" ({', '.join(notes)})" if notes else ""))


def show_status(s):
    print("printer:", s["printer"], "" if s["online"] else "(offline)")
    print("state:", s["state"].lower() or "unknown")
    job = s.get("job")
    if job:
        print("job:", job["name"])
        if s["printing"]:
            print("stage:", job["stage"])
            print(f"progress: {job['percent']}%, layer {job['layer']}/{job['layers']}, {duration(job['seconds_left'])} left")
    for e in s["extruders"]:
        print(f"{e['name']} ({e['diameter']:g} mm): {e['temperature']} C, target {e['target']}")
    for part in ("bed", "chamber"):
        if part in s:
            print(f"{part}: {s[part]['temperature']:g} C, target {s[part]['target']:g}")
    for p in s["problems"]:
        print(f"printer message {p['code']}: {p['text'] or '(no description)'}")


def show_ams(s):
    print("printer:", s["printer"])
    for u in s["units"]:
        parts = [f"{u['temperature']:g} C"]
        if "humidity_percent" in u:
            parts.append(f"humidity {u['humidity_percent']}%")
        if "humidity_level" in u:
            parts.append(f"humidity level {u['humidity_level']}/5")
        if "drying_minutes_left" in u:
            parts.append(f"drying, {u['drying_minutes_left']}m left")
        if u["extruders"]:
            parts.append("feeds " + "+".join(u["extruders"]))
        print(f"{u['unit']}:", ", ".join(parts))
    for t in s["trays"]:
        if not t["loaded"]:
            text = "empty"
        elif "material" not in t:
            text = "filament not set"
        else:
            text = " ".join(x for x in (t["name"] or t["material"], color(t["color"])) if x)
            left = [f"{t['remaining_percent']}%"] if "remaining_percent" in t else []
            left += [f"{t['remaining_grams']} g"] if "remaining_grams" in t else []
            text += f"  {' / '.join(left)} left" if left else ""
        print(f"  {t['slot']}: {text}" + (f"  [{'+'.join(t['extruders'])} nozzle]" if t["extruders"] else ""))


def show_print(s):
    print("printer:", s["printer"])
    print("check:", s["status"])
    for m in s["mapping"]:
        side = f", {m['extruder']} nozzle" if "extruder" in m else ""
        target = f"{m['to']} ({m.get('to_name') or m['to_material']} {color(m['to_color'])})" if m["to"] else "NO SLOT"
        print(f"  filament {m['slot']} ({m['material']} {color(m['color'])}, {m['grams']:g} g{side}) -> {target}")
    if s["options"]:
        print("options:", ", ".join(f"{k}={v}" for k, v in s["options"].items()))
    for m in s["messages"]:
        print(f"{m['level']}:", " ".join(m["text"].split()))


# ---------------------------------------------------------------- commands that take a while

def wait_for_slice(remote, plate, result, quiet):
    params = {"plate": plate or result["plate"]}
    last, idle_since = -1, None
    while not result["result"]:
        if result["slicing"]:
            idle_since = None
            if not quiet and result["percent"] >= last + 20:
                last = result["percent"]
                print(f"slicing: {last}%", file=sys.stderr)
        else:
            idle_since = idle_since or time.time()
            if time.time() - idle_since > 3:  # stopped without a result
                break
        time.sleep(0.3)
        result = remote.call("slice.status", params)
        state = remote.call("dialog")
        if state["dialog"]:
            raise RemoteError({"code": NEEDS_ANSWER, "message": "Bambu Studio is asking a question", "data": state["dialog"]})
    return result


def wait_for_print_checks(remote, seconds=45):
    """The dialog fetches the printer list and status in the background; wait until its verdict holds still."""
    deadline, previous, since = time.time() + seconds, None, time.time()
    while True:
        s = remote.call("print.status")
        if s["question"]:
            raise RemoteError({"code": NEEDS_ANSWER, "message": "Bambu Studio is asking a question", "data": s["question"]})
        verdict = (s.get("status"), s.get("can_send"), json.dumps(s.get("mapping")), json.dumps(s.get("messages")))
        if verdict != previous:
            previous, since = verdict, time.time()
        settled = s["open"] and (s["can_send"] or any(m["level"] == "error" for m in s["messages"]))
        if time.time() - since > (3 if settled else 15) or time.time() > deadline:
            return s
        time.sleep(0.5)


def follow_send(remote, accept_warnings):
    """Watch the send job: Bambu Studio reports success itself; anything else is not a started print."""
    started, last, stopped_since = time.time(), "", None
    while time.time() - started < 600:
        s = remote.call("print.status")
        if s["sent"]:
            print("sent: Bambu Studio reports the print job was sent")
            return 0
        if not s["open"]:
            print("NOT SENT: the print dialog was closed")
            return 1
        if s["question"]:
            show_dialog(s["question"])
            if s["question"]["title"] != "Pre-print check" or not accept_warnings:
                try:
                    remote.call("print.answer", {"accept": False})
                    remote.call("print.close")
                    print("NOT SENT (use --accept-warnings to print anyway)")
                except RemoteError:
                    print("NOT SENT: answer the dialog in the Bambu Studio window")
                return 1
            remote.call("print.answer", {"accept": True})
            stopped_since = None
        elif s["sending"]:
            stopped_since = None
            if s["send_message"] != last:
                last = s["send_message"]
                print("sending:", last)
        else:
            stopped_since = stopped_since or time.time()
            if time.time() - stopped_since > 10:
                print("NOT SENT:", s["send_error"].strip() or s["send_message"] or "Bambu Studio did not start sending")
                return 1
        time.sleep(0.3)
    print("NOT CONFIRMED: still sending after 10 minutes; look at the Bambu Studio window")
    return 1


def do_print(remote, plate, printer, mapping, confirm, accept_warnings, raw):
    opened = remote.call("print.open", {"plate": plate, "printer": printer, "visible": confirm}, timeout=60)
    keep_open = False
    try:
        s = wait_for_print_checks(remote)
        if s["open"] and mapping:
            remote.call("print.map", {"map": mapping})
            s = wait_for_print_checks(remote)
        if not s["open"]:
            sys.exit("the print dialog did not open")
        if raw:
            print(json.dumps(s, indent=2))
        else:
            print("plate:", opened["plate"])
            show_print(s)
        # A mapping the user asked for must survive the re-check.
        now = {str(m["slot"]): m["to"] for m in s["mapping"]}
        lost = [k for k, v in mapping.items() if (now.get(k) or "").lower() != v.lower()]
        if lost:
            print("NOT SENT: the requested mapping did not hold for filament", ", ".join(lost))
            return 1
        if not s["can_send"]:
            print("result: cannot be printed now" if not confirm else "NOT SENT: cannot be printed now")
            return 1
        if not confirm:
            print("DRY RUN: nothing was sent. Add --confirm to start this print.")
            return 0
        remote.call("print.send", {"confirm": True, "printer_id": opened["printer_id"], "mapping": now,
                                   "accept_warnings": accept_warnings})
        keep_open = True  # follow_send() closes it, or the user does
        return follow_send(remote, accept_warnings)
    finally:
        if not keep_open:
            try:
                remote.call("print.close")
            except RemoteError:
                pass


# ---------------------------------------------------------------- command line

class Args:
    """Words and flags of one command; anything left over is an error."""

    def __init__(self, words):
        self.words = list(words)

    def flag(self, name):
        if name in self.words:
            self.words.remove(name)
            return True
        return False

    def option(self, name):
        for i, word in enumerate(self.words):
            if word.startswith(name + "="):
                del self.words[i]
                return word[len(name) + 1:]
            if word == name:
                if i + 1 == len(self.words):
                    sys.exit(f"{name} needs a value")
                value = self.words[i + 1]
                del self.words[i:i + 2]
                return value
        return None

    def take(self, what=None):
        if self.words and not self.words[0].startswith("--"):
            return self.words.pop(0)
        if what:
            sys.exit(f"missing {what}\n\n{__doc__}")
        return None

    def number(self, what):
        word = self.take()
        if word is not None and not word.isdigit():
            sys.exit(f"{what} must be a number, not {word!r}")
        return int(word) if word else None

    def done(self):
        if self.words:
            sys.exit(f"unexpected argument {self.words[0]!r}\n\n{__doc__}")


def path_of(word):
    return os.path.abspath(os.path.expanduser(word))


def shot_params(a):
    """[PATH] [W H]"""
    path = None if a.words and a.words[0].isdigit() else a.take()
    width, height = a.number("the width"), a.number("the height")
    if width and not height:
        sys.exit("give both width and height")
    params = {"path": path_of(path or DEFAULT_SHOT)}
    os.makedirs(os.path.dirname(DEFAULT_SHOT), exist_ok=True)
    if width:
        params.update(width=width, height=height)
    return params


def run(cmd, a, connect, raw):
    def finish(result, show):
        print(json.dumps(result, indent=2)) if raw else show(result)
        return 0

    def call(method, params=None, show=print, timeout=30):
        a.done()
        return finish(connect().call(method, params, timeout), show)

    if cmd == "ping":
        return call("ping", show=lambda s: print(f"{s['app']} {s['version']}, pid {s['pid']}, {s['binary']}"))
    if cmd == "state":
        return call("state", show=show_state)
    if cmd == "open":
        params = {"force": a.flag("--force"), "new": a.flag("--new"), "path": path_of(a.take("PATH"))}
        return call("open", params, show_state, timeout=300)
    if cmd == "reload":
        return call("reload", {"force": a.flag("--force")}, show_state, timeout=300)
    if cmd == "save":
        params = {"force": a.flag("--force")}
        path = a.take()
        if path:
            params["path"] = path_of(path)
        return call("save", params, lambda s: print("saved", s["path"]), timeout=300)
    if cmd == "export-gcode":
        params = {"force": a.flag("--force"), "path": path_of(a.take("PATH")), "plate": a.number("the plate")}
        return call("export-gcode", params, lambda s: print(f"exported plate {s['plate']} to {s['path']} ({s['bytes']} bytes)"), 300)

    if cmd == "presets":
        kind, text = a.take(), a.take() or ""
        if not kind:
            def show(s):
                print("printer:", s["printer"])
                print("process:", s["process"])
                for f in s["filaments"]:
                    print(f"filament {f['slot']}: {f['preset']} {f['color']}")
            return call("state", show=show)

        def show(s):
            in_use = {f["preset"] for f in s["filaments"]} if kind == "filament" else {s["selected"]}
            for p in s["presets"]:
                if text.lower() in p["name"].lower():
                    note = "" if p["kind"] == "system" else f"  ({p['kind']})"
                    print(("* " if p["name"] in in_use else "  ") + p["name"] + note)
        return call("presets", {"type": kind}, show)
    if cmd == "set-preset":
        params = {"force": a.flag("--force")}
        kind, _, slot = a.take("printer, filament or process").partition(":")
        if slot and not slot.isdigit():
            sys.exit("the filament slot must be a number, like filament:2")
        params.update(type=kind, name=a.take("NAME"), slot=int(slot or 1))
        return call("set-preset", params, show_state, timeout=120)
    if cmd == "settings":
        keys, a.words = a.words, []

        def show(s):
            for o in s["settings"]:
                choices = f"  one of: {', '.join(o['choices'])}" if keys and "choices" in o else ""
                print(f"{o['key']} = {o['value']}{' ' + o['unit'] if o.get('unit') and o['unit'] != '%' else ''}"
                      f"   ({o.get('label') or '-'}, {o['where']}){choices}")
        return call("settings", {"keys": keys}, show)
    if cmd == "set":
        if not a.words or any("=" not in w for w in a.words):
            sys.exit("usage: bs_remote.py set KEY=VALUE ...")
        values, a.words = dict(w.split("=", 1) for w in a.words), []
        return call("set", {"values": values}, lambda s: [print(f"{c['key']}: {c['old']} -> {c['value']}") for c in s["changed"]], 60)

    if cmd == "slice":
        plate = a.number("the plate")
        a.done()
        remote = connect()
        result = wait_for_slice(remote, plate, remote.call("slice", {"plate": plate}, timeout=120), raw)
        finish(result, show_slice)
        return 0 if result["result"] and result["result"]["ready_to_print"] else 1
    if cmd == "result":
        return call("slice.status", {"plate": a.number("the plate")}, show_slice)

    if cmd == "printers":
        return call("printers", show=show_printers)
    if cmd == "select-printer":
        return call("select-printer", {"printer": a.take("NAME")}, lambda s: print("selected", s["name"]))
    if cmd in ("status", "ams"):
        return call(cmd, {"printer": a.take()}, show_status if cmd == "status" else show_ams)

    if cmd == "print":
        confirm, accept = a.flag("--confirm"), a.flag("--accept-warnings")
        if a.flag("--dry-run") and confirm:
            sys.exit("--dry-run and --confirm cannot be used together")
        printer, mapping = a.option("--printer"), a.option("--map")
        plate = a.number("the plate")
        a.done()
        pairs = [p.split("=", 1) for p in mapping.split(",")] if mapping else []
        if any(len(p) != 2 or not p[0].isdigit() or not p[1] for p in pairs):
            sys.exit("--map looks like 1=A2,2=B1 (project filament = AMS slot)")
        return do_print(connect(), plate, printer, dict(pairs), confirm, accept, raw)

    if cmd == "shot":
        return call("shot", shot_params(a), lambda s: print("saved", s["path"]))
    if cmd == "view":
        whole = a.flag("--plate")
        view = a.take("the view name")
        return call("shot", {**shot_params(a), "view": view, "whole_plate": whole}, lambda s: print("saved", s["path"]))

    if cmd == "dialog":
        button = a.take()
        if button:
            return call("dialog.answer", {"button": button}, lambda s: print("pressed", s["pressed"]))
        return call("dialog", show=lambda s: show_dialog(s["dialog"]) if s["dialog"] else print("no dialog is open"))
    sys.exit(f"unknown command {cmd!r}\n\n{__doc__}")


def main(argv):
    a = Args(argv)
    if not argv or a.flag("-h") or a.flag("--help"):
        print(__doc__)
        return 0
    raw = a.flag("--json")
    path = a.option("--socket") or socket_path()
    cmd = a.take("a command")
    try:
        return run(cmd, a, lambda: Remote(path), raw)
    except RemoteError as e:
        print(("REFUSED: " if e.code == -32000 else "") + str(e), file=sys.stderr)
        if e.code == NEEDS_ANSWER and e.data:
            show_dialog(e.data)
            print("answer in the window" + (", or with: bs_remote.py dialog BUTTON" if e.data["answerable"] else ""))
        elif isinstance(e.data, list):
            for item in e.data:
                print("  " + " ".join(str(item.get("text", item)).split()), file=sys.stderr)
        return 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        sys.exit(130)
