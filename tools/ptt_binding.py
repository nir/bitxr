"""Follows, live, the aircraft flown in DCS and its controller binding for
"COMM Push to talk (VOIP)". A test for BitXR's push-to-talk: nothing is added
to DCS and no key is sent; it only reads two things DCS writes anyway:

  Saved Games/DCS/Logs/dcs.log       the aircraft, at each spawn
  Saved Games/DCS/Config/Input/...   the bindings, as changed in DCS's controls

Run it before or during a flight; Ctrl+C ends it.

  python tools/ptt_binding.py [--dcs <Saved Games folder>] [--seconds n]
  python tools/ptt_binding.py --all     every aircraft's binding, and exit
"""
import argparse
import os
import re
import sys
import time

DEVICE = "Oculus Touch"  # what DCS calls the controllers, Quest 3 included
COMMAND = "d1731p"       # iCommandVoIPRadioPushToTalkEnableDisableVoice; the same in every language
# SRS already reads these aircraft's own push-to-talk button.
SKIP = {"P-51D", "TF-51D", "Bf-109K-4"}
# Aircraft whose bindings folder is not simply the start of their name.
FOLDERS = {"P-47D-40": ["P-47D-30"], "AH-64D_BLK_II": ["AH-64D_BLK_II_PLT", "AH-64D_BLK_II_CPG"]}

# DCS numbers the controller buttons JOY_BTN1.. in groups, odd left and even
# right. While a hand holds the virtual stick or throttle its buttons have
# other numbers: assumed here are the stick in the right hand and the throttle
# in the left. "Axe Button" is DCS's name for the stick click.
PARTS = ["trigger", "{AX}", "{BY}", "stick click", "menu"]


def button(key):
    """'JOY_BTN17' -> 'Right stick click'; None if not a known button."""
    m = re.fullmatch(r"JOY_BTN(\d+)", key)
    if not m:
        return None
    n = int(m[1])
    if 1 <= n <= 10:     # free hands
        left, part = n % 2 == 1, PARTS[(n - 1) // 2]
    elif 11 <= n <= 18:  # odd: the virtual stick, even: the throttle
        left, part = n % 2 == 0, PARTS[(n - 11) // 2]
    else:
        return None
    part = part.replace("{AX}", "X" if left else "A").replace("{BY}", "Y" if left else "B")
    return ("Left " if left else "Right ") + part


def parse_lua(text):
    """The table in one of DCS's 'local x = { ... } return x' files."""
    tokens = re.findall(r'"(?:[^"\\]|\\.)*"|[{}\[\]=,]|[^\s{}\[\]=,"]+', text[text.index("{"):])
    pos = 0

    def value():
        nonlocal pos
        t = tokens[pos]
        pos += 1
        if t != "{":
            if t[0] == '"':
                return re.sub(r"\\(.)", r"\1", t[1:-1])
            if t in ("true", "false"):
                return t == "true"
            return float(t) if "." in t or "e" in t.lower() else int(t)
        table = {}
        while tokens[pos] != "}":
            if tokens[pos] == ",":
                pos += 1
                continue
            if tokens[pos] != "[":
                raise ValueError("unexpected " + tokens[pos])
            pos += 1
            k = value()
            if tokens[pos:pos + 2] != ["]", "="]:
                raise ValueError("expected ]=")
            pos += 2
            table[k] = value()
        pos += 1
        return table

    return value()


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def stamp(path):
    try:
        s = os.stat(path)
        return s.st_mtime_ns, s.st_size
    except OSError:
        return None


def files(inputs, folder):
    return (os.path.join(inputs, folder, "joystick", DEVICE + ".diff.lua"),
            os.path.join(inputs, folder, "modifiers.lua"))


def binding(inputs, folder):
    """The button combos for push-to-talk: {('Left Y', 'Right stick click')}.
    The last one is the button, those before it are held first."""
    diff, mods = files(inputs, folder)
    if not os.path.exists(diff):
        return set(), []
    modifiers = parse_lua(read(mods)) if os.path.exists(mods) else {}
    combos, notes = set(), []
    for cmd, entry in parse_lua(read(diff)).get("keyDiffs", {}).items():
        if not cmd.startswith(COMMAND):
            continue
        for combo in entry.get("added", {}).values():
            names = []
            for r in combo.get("reformers", {}).values():
                m = modifiers.get(r, {})
                ok = m.get("device") == DEVICE and not m.get("switch")
                names.append(button(m["key"]) if ok else None)
                if not names[-1]:
                    notes.append(f"can't use modifier {r!r}")
            names.append(button(combo["key"]))
            if not names[-1]:
                notes.append(f"unknown button {combo['key']}")
            if all(names):
                combos.add(tuple(names))
    return combos, notes


def folders_for(inputs, aircraft):
    if aircraft in FOLDERS:
        return FOLDERS[aircraft]
    have = [d for d in os.listdir(inputs) if os.path.isdir(os.path.join(inputs, d))]
    # P-51D-30-NA and SpitfireLFMkIXCW use the folder of the plain aircraft.
    match = [d for d in have if aircraft.startswith(d)]
    return [max(match, key=len)] if match else []


def describe(inputs, folder):
    if folder in SKIP:
        return "skipped, SRS already hears this aircraft's own push-to-talk"
    combos, notes = binding(inputs, folder)
    text = " or ".join(sorted(" + ".join(c) for c in combos)) or "not bound on the controllers"
    return text + (f"  ({'; '.join(notes)})" if notes else "")


def say(text):
    print(time.strftime("%H:%M:%S"), text, flush=True)


class Log:
    """Tails dcs.log. DCS starts the file anew at each start."""

    def __init__(self, path):
        self.path, self.pos, self.rest, self.head = path, 0, b"", b""

    def events(self):
        """('spawn', type) and ('stop', None), in order."""
        try:
            with open(self.path, "rb") as f:
                head = f.read(64)  # its first line has the start time
                if not head.startswith(self.head) or os.fstat(f.fileno()).st_size < self.pos:
                    self.pos, self.rest = 0, b""
                self.head = head
                f.seek(self.pos)
                new = f.read()
        except OSError:
            return
        self.pos += len(new)
        *lines, self.rest = (self.rest + new).split(b"\n")
        for line in lines:
            m = re.search(rb"MissionSpawn:spawnLocalPlayer [^,]*,(.+?)\s*$", line)
            if m:
                yield "spawn", m[1].decode("utf-8", "replace")
            elif re.search(rb"Dispatcher \(Main\): Stop", line):
                yield "stop", None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dcs", default=os.path.expanduser(r"~\Saved Games\DCS"))
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--seconds", type=float, help="stop after this long")
    a = ap.parse_args()
    inputs = os.path.join(a.dcs, "Config", "Input")

    if a.all:
        for d in sorted(os.listdir(inputs)):
            if os.path.isdir(os.path.join(inputs, d)):
                print(f"{d:24} {describe(inputs, d)}")
        return

    log = Log(os.path.join(a.dcs, "Logs", "dcs.log"))
    aircraft, first = None, True
    shown, seen = None, None
    end = time.monotonic() + a.seconds if a.seconds else None
    while not end or time.monotonic() < end:
        before = aircraft
        for kind, name in log.events():
            if not first:
                say(f"DCS: {'in ' + name if name else 'left the mission'}")
            aircraft = name
        if first or aircraft != before:
            if first:
                say(f"now in {aircraft}" if aircraft else "not in an aircraft; waiting for DCS")
            first, shown, seen = False, None, None
        if aircraft:
            folders = folders_for(inputs, aircraft)
            now = [stamp(p) for f in folders for p in files(inputs, f)]
            if now != seen:
                try:
                    text = "; ".join(f"{f}: {describe(inputs, f)}" for f in folders) or "no bindings folder"
                except (ValueError, IndexError, KeyError):
                    text = None  # DCS is writing the file; try again
                if text:
                    seen = now
                    if text != shown:
                        say("    push-to-talk " + ("changed to " if shown else "is ") + text)
                        shown = text
        time.sleep(0.5)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
