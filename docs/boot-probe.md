# Testing a game on a computer with the boot probe

The boot probe (`MaxPS4-iOS/Tools/ps4-boot-probe.cpp`) runs a game on Linux
with MaxPS4's own engine: the same FEX JIT, the same PS4 services (HLE) and the
same GPU command processing. Drawing goes through the CPU, so there is no
Metal and no iPhone. It reached Sleeping Dogs' first mission (PR #349). A
hypothesis is tested in minutes, instead of an IPA build, an install and a
manual run on the phone.

Game files are only read and never leave your computer. Do not commit them
or attach them to a report.

## What you need

- **Linux.** An ARM64 Linux runs FEX natively and is the fastest. Options:
  an Apple Silicon Mac with a Linux virtual machine (UTM) or
  `docker run --platform linux/arm64`, a Raspberry Pi 5, or an ARM server.
  On an x86-64 PC (Linux, or Windows with WSL2), FEX's ARM64 code runs through
  a simulator: it works, but expect a game to run many times slower.
- The tools: `sudo apt install git cmake ninja-build clang python3`.
- The game, already extracted. Copy the game's folder from the iPhone
  (Files app → MaxPS4 → `Jeux` → the game's folder, for example `CUSA01004`, which
  holds `eboot.bin` and `sce_module/`) to the computer.

## Build (once, then after each update of the repository)

```sh
git clone https://github.com/MaxFRdev/MaxPS4.git && cd MaxPS4
bash scripts/build-boot-probe.sh
```

The script fetches the pinned FEX sources that CI uses, applies MaxPS4's
patches, and builds the probe. It prints the probe's path:
`build/boot-probe/fex/Bin/maxps4-boot-probe`. A later run rebuilds only what
changed.

## Run

```sh
build/boot-probe/fex/Bin/maxps4-boot-probe ~/games/CUSA01004 frames press saves 2>&1 | tee probe.log
```

- `frames`: a folder that receives the images the game shows, as `frame-NNNN.png`.
- `press`: presses Cross (and sometimes Options) to get past title screens and menus.
  Use `-` to press nothing.
- `saves`: a folder for the game's saves. Without it, mounting a save fails.

Every 60 images, the probe prints what each game thread is doing. To read
guest memory while the game runs, add a fifth argument: a question file.
Write `<hex address> <decimal length>` lines into it, and the probe prints that
memory and then deletes the file.

Send `probe.log` (and a few `frames/*.png` if the picture matters) instead of an
iPhone report: it shows the same threads, flags and waits.
