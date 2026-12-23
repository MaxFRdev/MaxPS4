#!/usr/bin/env python3
"""MaxPS4 automatic test run on an iPhone plugged into a computer (Linux,
macOS or Windows), with a pass/fail verdict and a regression check.

One cycle per game: (optionally) install an IPA, ask MaxPS4 to start the game
by itself, launch MaxPS4, let the game run --seconds, read the live report
MaxPS4 rewrites every second (Documents/Rapports/<ID>-en-cours.txt), stop
MaxPS4 and judge the run:
  - FAIL if the game stopped by itself (a final report appeared), MaxPS4
    closed (a closure report), the JIT never started, no image was shown,
    or the average game rate is under --min-fps;
  - REGRESSION if the game rate fell more than --max-drop % under the last
    passing run of the same game kept in --out (verdicts.json).
Reports and the summary stay in --out; nothing is sent anywhere. The exit
status is 0 when every game passed, 1 otherwise.

The JIT: with a pairing file imported in MaxPS4 (JIT screen) and "Activer
automatiquement au lancement" on, MaxPS4 enables it by itself at launch, so no
one has to touch the iPhone. Without one, MaxPS4 falls back on StikDebug;
--stikdebug then brings MaxPS4 back once StikDebug has run.

Needs: Python 3.9+, `pip install pymobiledevice3` (version 9 or later), the iPhone plugged in by USB
and trusted, Developer Mode on. On iOS 17+, start the tunnel daemon first and
leave it running (Linux/macOS: sudo; Windows: an administrator terminal):
    sudo python3 -m pymobiledevice3 remote tunneld

Windows: install Python from the Microsoft Store or `winget install -e --id
Python.Python.3.12`, then use `py` for `python3`; run tunneld in a Terminal
(administrator) and this script in a normal one:
    py -m pip install pymobiledevice3
    py scripts\\maxps4-autotest.py --title CUSA01004 --seconds 180
If Windows refuses a pycryptodome module (error 0xe1), allow it in Windows
Security's protection history, or turn Smart App Control off, then reinstall
it: `py -m pip install --force-reinstall pycryptodome`.

Installing: an IPA must be signed for this iPhone. --sign uses zsign with the
user's own certificate (.p12) and provisioning profile; otherwise install the
IPA with SideStore first and run without --ipa.

Examples:
    python3 scripts/maxps4-autotest.py --title CUSA05379
    python3 scripts/maxps4-autotest.py --title CUSA05379 CUSA01004 --seconds 180 --min-fps 20
    python3 scripts/maxps4-autotest.py --ipa MaxPS4.ipa --sign cert.p12 profile.mobileprovision --title CUSA05379
"""
import argparse
import asyncio
import json
import os
import re
import subprocess
import sys
import tempfile
import time

AUTOLAUNCH = "/Documents/MaxPS4-autolaunch.txt"
# Written before this script stops MaxPS4: the closure report MaxPS4 makes
# from the run it interrupted then says so, instead of blaming iOS.
STOPPED = "/Documents/MaxPS4-autotest-stopped.txt"
REPORTS = "/Documents/Rapports"
LIVE_SUFFIX = "-en-cours.txt"


# --- Reading a report (no iPhone needed: tested by scripts/test-maxps4-autotest.py) ---

def measures(text):
    """What a live report says about a run: seconds since the JIT started,
    images shown, the game's and the display's rates (each 'Cadence' line,
    averaged), and the missing PS4 functions called."""
    found = {"seconds": None, "displayed": None, "game_fps": None, "shown_fps": None, "missing_called": 0,
             "frozen_for": None, "active_fps": None}
    started = re.search(r"Depuis le démarrage du JIT : (\d+) s", text)
    if started:
        found["seconds"] = int(started.group(1))
    # Older builds: "images affichées N"; newer ones: "copies acquittées N"
    # (frames VideoOut handed to Metal) on the same line.
    shown = re.search(r"images affichées (\d+)", text) or re.search(r"copies acquittées (\d+)(?![\d./])", text)
    if shown:
        found["displayed"] = int(shown.group(1))
    rates = re.findall(r"Cadence(?: VideoOut)? : jeu ([\d.]+) images/s · (?:affichées|copies acquittées) ([\d.]+)/s", text)
    if rates:
        found["game_fps"] = sum(float(game) for game, _ in rates) / len(rates)
        found["shown_fps"] = sum(float(shown) for _, shown in rates) / len(rates)
    # Metal's last window that presented frames, and how long ago it was:
    # a game that showed frames, then none for a while, froze.
    active = re.search(r"dernière fenêtre active\) : ([\d.]+) images/s .*?mesure il y a ([\d.]+) s", text)
    if active:
        found["active_fps"] = float(active.group(1))
        found["frozen_for"] = float(active.group(2))
    missing = re.search(r"Fonctions PS4 manquantes appelées : (\d+)", text)
    if missing:
        found["missing_called"] = int(missing.group(1))
    return found


# Seconds without a new image, after some were shown, that make a run frozen.
FROZEN = 10


def judge(title, live, final, closure, min_fps, previous, max_drop):
    """The verdict of one run: a dict with 'title', 'verdict' (PASS, FAIL or
    REGRESSION), 'reasons' and the measures. `live`, `final` and `closure` are
    report texts (or None); `previous` is the last passing verdict of the game."""
    reasons = []
    found = measures(live or "")
    if closure is not None:
        reasons.append("MaxPS4 closed during the run (closure report)")
    if final is not None:
        reasons.append("the game stopped by itself (final report)")
    if live is None:
        reasons.append("no live report: the game never started (JIT, game not found?)")
    else:
        if found["seconds"] is None:
            reasons.append("the JIT never started")
        if not found["displayed"]:
            reasons.append("no image shown")
        frozen = found["displayed"] and found["frozen_for"] is not None and found["frozen_for"] >= FROZEN
        if frozen:
            at = f", about {found['seconds'] - found['frozen_for']:.0f} s after the JIT started" if found["seconds"] else ""
            reasons.append(f"frozen: no new image for {found['frozen_for']:.0f} s{at}"
                           f" (it ran at {found['active_fps']:.1f} images/s before)")
        elif found["game_fps"] is not None and found["game_fps"] < min_fps:
            reasons.append(f"game rate {found['game_fps']:.1f} images/s under {min_fps}")
    verdict = "FAIL" if reasons else "PASS"
    if verdict == "PASS" and previous and previous.get("game_fps") and found["game_fps"] is not None:
        floor = previous["game_fps"] * (1 - max_drop / 100)
        if found["game_fps"] < floor:
            verdict = "REGRESSION"
            reasons.append(f"game rate {found['game_fps']:.1f} images/s, {previous['game_fps']:.1f} last time"
                           f" (more than {max_drop} % lower)")
    return {"title": title, "verdict": verdict, "reasons": reasons, **found}


def closure_time(name):
    """When a closure report's run last wrote its live report (the stamp in
    '<ID>-fermeture-YYYYmmdd-HHMMSS.txt', the iPhone's local time), as an
    epoch; None for any other name."""
    stamp = re.search(r"-fermeture-(\d{8}-\d{6})\.txt$", name)
    if not stamp:
        return None
    return time.mktime(time.strptime(stamp.group(1), "%Y%m%d-%H%M%S"))


# --- Driving the iPhone ---

def run(*command, check=True):
    print("+", " ".join(command), flush=True)
    return subprocess.run(command, check=check)


def device_tool(*arguments, check=True):
    return run(sys.executable, "-m", "pymobiledevice3", *arguments, check=check)


async def find_bundle(lockdown, wanted):
    from pymobiledevice3.services.installation_proxy import InstallationProxyService
    if wanted:
        return wanted
    apps = await InstallationProxyService(lockdown=lockdown).get_apps(application_type="User")
    for bundle, info in apps.items():
        name = f"{info.get('CFBundleDisplayName', '')} {info.get('CFBundleName', '')}"
        if "MaxPS4" in name:
            return bundle
    sys.exit("MaxPS4 is not installed on this iPhone (or pass --bundle)")


async def listing(afc):
    try:
        return set(await afc.listdir(REPORTS))
    except Exception:
        return set()


async def read(afc, name):
    try:
        return (await afc.get_file_contents(f"{REPORTS}/{name}")).decode("utf-8", "replace")
    except Exception:
        return None


async def mark_stop(afc):
    try:
        await afc.set_file_contents(STOPPED, time.strftime("%Y-%m-%d %H:%M:%S\n").encode())
    except Exception:
        pass


async def stop(afc, bundle):
    # Ends the run (and the game) so the next one starts fresh; best effort.
    await mark_stop(afc)
    device_tool("developer", "dvt", "pkill", "--tunnel", "", "--bundle", bundle, check=False)


async def test_game(afc, bundle, title, args, previous):
    before = await listing(afc)
    live_name = f"{title}{LIVE_SUFFIX}"
    await afc.set_file_contents(AUTOLAUNCH, (title + "\n").encode())
    # Started fresh: the request is read when the home screen appears. A
    # MaxPS4 still running is killed: its closure report says so.
    await mark_stop(afc)
    if device_tool("developer", "dvt", "launch", "--tunnel", "", "--kill-existing", bundle, check=False).returncode:
        sys.exit("MaxPS4 could not be launched. On iOS 17 or later, the tunnel must be running in another "
                 "terminal (Windows: an administrator terminal; Linux/macOS: sudo):\n"
                 "    python3 -m pymobiledevice3 remote tunneld\n"
                 "Developer Mode must be on and the iPhone unlocked.")
    started = time.time()
    deadline = started + args.seconds + args.startup
    brought_back = False
    final = closure = None
    while time.time() < deadline:
        await asyncio.sleep(5)
        new = sorted(name for name in await listing(afc) - before if name.endswith(".txt") and not name.endswith(LIVE_SUFFIX))
        for name in new:
            # Each report is read and saved once, not at every look.
            before.add(name)
            text = await read(afc, name)
            save(args.out, name, text)
            if "-fermeture-" in name:
                # MaxPS4 makes one at launch from a live report a previous run
                # left (a run stopped from outside): not a closure of this run.
                ended = closure_time(name)
                if ended is not None and ended < started - 5:
                    print("  (closure of an earlier run, made at launch: not this run's)", flush=True)
                    continue
                closure = text or ""
            elif name.startswith(title):
                final = text or ""
        if final is not None or closure is not None:
            break
        live = await read(afc, live_name)
        seconds = measures(live or "")["seconds"]
        if seconds is not None and seconds >= args.seconds:
            break
        if args.stikdebug and not brought_back and time.time() > started + 45:
            # StikDebug may stay in front once the JIT is enabled: bring
            # MaxPS4 back once (not killed), which goes on with the launch.
            brought_back = True
            device_tool("developer", "dvt", "launch", "--tunnel", "", "--no-kill-existing", bundle, check=False)
    live = await read(afc, live_name)
    await stop(afc, bundle)
    if live is not None:
        save(args.out, f"{title}-{time.strftime('%Y%m%d-%H%M%S')}-autotest.txt", live)
    # Kept here: left on the iPhone, MaxPS4 would turn it into a closure
    # report at its next launch, as if this run had crashed.
    try:
        await afc.rm(f"{REPORTS}/{live_name}")
    except Exception:
        pass
    return judge(title, live, final, closure, args.min_fps, previous, args.max_drop)


def save(folder, name, text):
    if text is None:
        return
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, name)
    with open(path, "w", encoding="utf-8") as file:
        file.write(text)
    print("Report:", path, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--title", nargs="+", required=True, help="TITLE_IDs of games in MaxPS4's Jeux folder, or 'recent'")
    parser.add_argument("--seconds", type=int, default=120, help="how long each game runs once the JIT started")
    parser.add_argument("--startup", type=int, default=180, help="extra seconds allowed for the JIT and the game to start")
    parser.add_argument("--min-fps", type=float, default=1.0, help="lowest average game rate that passes")
    parser.add_argument("--max-drop", type=float, default=25.0, help="largest drop in %% from the last passing run")
    parser.add_argument("--stikdebug", action="store_true", help="no pairing file: bring MaxPS4 back after StikDebug")
    parser.add_argument("--ipa", help="IPA to install first")
    parser.add_argument("--sign", nargs=2, metavar=("P12", "PROFILE"), help="sign --ipa with zsign first")
    parser.add_argument("--password", default="", help="the .p12's password")
    parser.add_argument("--bundle", help="MaxPS4's bundle identifier (found by name otherwise)")
    parser.add_argument("--out", default="reports", help="where reports and verdicts.json go")
    args = parser.parse_args()
    sys.exit(asyncio.run(autotest(args)))


async def autotest(args):
    # pymobiledevice3 9 and later: an asynchronous API.
    from pymobiledevice3.lockdown import create_using_usbmux
    from pymobiledevice3.services.house_arrest import HouseArrestService

    lockdown = await create_using_usbmux()
    if args.ipa:
        ipa = args.ipa
        if args.sign:
            ipa = os.path.join(tempfile.mkdtemp(), "MaxPS4-signed.ipa")
            run("zsign", "-k", args.sign[0], "-p", args.password, "-m", args.sign[1], "-o", ipa, "-z", "9", args.ipa)
        device_tool("apps", "install", ipa)
    bundle = await find_bundle(lockdown, args.bundle)
    print("MaxPS4:", bundle, flush=True)
    afc = await HouseArrestService.create(lockdown, bundle, documents_only=True)

    history_path = os.path.join(args.out, "verdicts.json")
    history = {}
    if os.path.exists(history_path):
        with open(history_path, encoding="utf-8") as file:
            history = json.load(file)
    results = []
    for title in args.title:
        result = await test_game(afc, bundle, title, args, history.get(title))
        results.append(result)
        rate = "-" if result["game_fps"] is None else f"{result['game_fps']:.1f} images/s"
        print(f"{title}: {result['verdict']} ({rate})" + "".join(f"\n  - {reason}" for reason in result["reasons"]), flush=True)
        if result["verdict"] == "PASS":
            history[title] = {**result, "date": time.strftime("%Y-%m-%d %H:%M:%S")}
    os.makedirs(args.out, exist_ok=True)
    with open(history_path, "w", encoding="utf-8") as file:
        json.dump(history, file, indent=2, ensure_ascii=False)
    with open(os.path.join(args.out, "summary.txt"), "w", encoding="utf-8") as file:
        for result in results:
            file.write(f"{result['title']}\t{result['verdict']}\t{result['game_fps']}\t" + "; ".join(result["reasons"]) + "\n")
    passed = all(result["verdict"] == "PASS" for result in results)
    print("All passed" if passed else "Some failed: see " + os.path.join(args.out, "summary.txt"), flush=True)
    return 0 if passed else 1


if __name__ == "__main__":
    main()
