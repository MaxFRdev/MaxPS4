# Automatic tests on iPhone (from a computer, over USB)

`scripts/maxps4-autotest.py` starts games on an iPhone plugged into a computer
(Linux, macOS or Windows), with nobody touching the phone. Each run gets a verdict,
and a run that got worse than the game's last passing run is flagged.

## What happens for each game

1. The script writes the game's TITLE_ID to `Documents/MaxPS4-autolaunch.txt`
   and launches MaxPS4.
2. MaxPS4 enables the JIT with the imported pairing file (JIT screen, "Activer
   automatiquement au lancement" on), checks it, then starts the game. Without a
   pairing file it asks StikDebug instead (`--stikdebug`).
3. The game runs `--seconds` (counted from the JIT start). The script reads the
   live report MaxPS4 rewrites every second (`Documents/Rapports/<ID>-en-cours.txt`),
   then stops MaxPS4.
4. Verdict:
   - **FAIL**: one of the following happened:
     - the game stopped by itself (it left a final report);
     - MaxPS4 closed (it left a closure report);
     - the JIT never started;
     - no image was shown;
     - the average game rate is under `--min-fps`.
   - **REGRESSION**: the game rate is more than `--max-drop` % (25 by default)
     under the game's last passing run.
   - **PASS**: otherwise.

The reports, `summary.txt` and `verdicts.json` (the last passing run of each game)
stay in `--out` (`reports` by default). Nothing is sent anywhere. The script exits
with 0 when every game passed, 1 otherwise, so it can run from a loop or a scheduler.

## Setup (once)

- On the iPhone:
  - turn Developer Mode on;
  - trust the computer;
  - in MaxPS4, import the pairing file on the JIT screen.
- On the computer, install `pymobiledevice3` 9 or later:

  ```bash
  python3 -m pip install pymobiledevice3
  ```

- On iOS 17 and later, start the tunnel daemon and leave it running. On Windows,
  run it from an administrator terminal instead of with `sudo`:

  ```bash
  sudo python3 -m pymobiledevice3 remote tunneld
  ```

- On Linux, `usbmuxd` must be running. It usually starts when the iPhone is plugged in.

## Examples

```bash
python3 scripts/maxps4-autotest.py --title CUSA05379
python3 scripts/maxps4-autotest.py --title CUSA05379 CUSA53178 --seconds 180 --min-fps 20
```

An IPA can be installed first with `--ipa`. It must be signed for this iPhone:
`--sign` uses zsign with your own certificate (.p12) and profile.

The verdict logic is tested without an iPhone by `scripts/test-maxps4-autotest.py`
(also run by the CI).
