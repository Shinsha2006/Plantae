---
name: plantae-build-toolchain
description: "How to compile Plantae firmware from this machine — bundled arduino-cli path, FQBN, and the mandatory partition scheme."
metadata: 
  node_type: memory
  type: reference
  originSessionId: 3ee9b47b-cb85-4f65-babf-024368707daa
  modified: 2026-09-10T18:52:21.997Z
---

`arduino-cli` is NOT on PATH, but Arduino IDE 2.3.10 ships one. Use it to compile Plantae without asking the user to build:

```
"C:\Users\Alec\AppData\Local\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe" compile --fqbn "esp32:esp32:esp32s3:PartitionScheme=min_spiffs,FlashSize=16M,PSRAM=opi" --config-file "C:\Users\Alec\.arduinoIDE\arduino-cli.yaml" "G:\My Drive\PROJECTS\YFC\Plantae"
```

arduino-cli 1.5.1, esp32 core 3.3.11, board `esp32:esp32:esp32s3`. Libraries live in `C:\Users\Alec\Documents\Arduino\libraries`. Add `--warnings all` to inspect warnings; `--clean` forces a full rebuild (slow — the incremental build is much faster).

**PartitionScheme=min_spiffs is mandatory.** The sketch is ~1.39 MB, which overflows the default 1.2 MB app partition at 106%. This is pre-existing, not caused by any edit: the untouched original measured 1,376,764 B = 105%. `min_spiffs` gives 1.9 MB app and is the only roomy scheme that keeps OTA, which the firmware uses. With it the build lands at 70% flash / 17% RAM.

Two warnings are pre-existing and expected — unused variable `esc` in `extractJsonScalar()`, unused function `precisionGainMaxMv()`. Don't report them as new.

**FlashSize=16M,PSRAM=opi are mandatory — the board is an N16R8.** Omitting them was a real
bug, not a cosmetic default. `PSRAM=disabled` selects the `qspi` prebuilt lib variant, whose
sdkconfig defines `CONFIG_SPIRAM_MODE_QUAD` and not `_OCT`. That made
`PLANTAE_OCTAL_MEMORY_BUILD` evaluate 0, so the sketch compiled the non-OPI pinout with nodes
2/3/4 on **GPIO 17/16/15** — pins bonded to the octal PSRAM die on an N16R8. That is the
physical reason nodes 3 and 4 never came online and `numActivePlants` sat at 2. With
`PSRAM=opi` the guard flips and nodes move to the safe 18/10/11/12. Node 2 therefore
migrates GPIO 17 to 10 and needs rewiring (moot once Rev E replaces the node pins with the
mux address/enable lines).

The 8 MB PSRAM is only reachable at runtime via `ps_malloc` / `heap_caps_malloc(MALLOC_CAP_SPIRAM)`;
the "22% RAM" figure in the compile output is internal SRAM only and does not move.
Keep the lock-in hot path (`cohRaw[]`, `cohUs[]`, the solver working set) in internal SRAM —
PSRAM latency would cost sample rate. Bulk per-plant state is what belongs in PSRAM.

`FlashSize=16M` alone does NOT enlarge the app partition: `min_spiffs` is a 4 MB scheme, so the
app stays 1.9 MB and LittleFS stays 128 KB. Using the real 16 MB needs a custom `partitions.csv`
(the stock 16 M schemes give a `ffat` partition, which LittleFS cannot mount — it needs one
labelled `spiffs`).

**Always compile after editing the .ino** rather than relying on static checks. See [[plantae-known-defects]].

**Flashing.** Upload with:

```
arduino-cli upload -p COM5 --fqbn "esp32:esp32:esp32s3:PartitionScheme=min_spiffs,FlashSize=16M,PSRAM=opi,UploadSpeed=115200" --config-file "C:\Users\Alec\.arduinoIDE\arduino-cli.yaml" --input-dir <build-path> .
```

The board moved from COM4 to COM5. **Add `UploadSpeed=115200`** — the default 921600 fails
intermittently on this cable with `Invalid head of packet (0x80)` or a pySerial `Write timeout`,
sometimes after already erasing part of the app partition. 115200 takes ~65 s and is reliable.

Arduino IDE respawns a `serial-monitor` helper that holds the port. Kill it in the same command
as the upload, otherwise it grabs COM5 again before esptool opens it:
`powershell -NoProfile -Command "Get-Process -Name 'serial-monitor' -ErrorAction SilentlyContinue | Stop-Process -Force"`

To read the device log without the IDE, open the port from PowerShell with `DtrEnable=$false`
and `RtsEnable=$false` (asserting either resets the board).

**Version control (added 11 Sep 2026).** The project IS a git repo now, but the object store
is deliberately OFF Google Drive — created with
`git init --separate-git-dir="C:\Users\Alec\PlantaeRepo\Plantae.git" .`. The work tree stays
on G: and only a `.git` *file* pointer sits there, so Drive never syncs thousands of loose
objects and the 96 %-full G: does not carry them. `docs/` holds 24 dated pre-git snapshots,
committed as-is.

**There is NO native C++ compiler on this machine** — no g++, gcc, clang++ or cl.exe. Arduino
IDE ships only `clangd.exe`/`clang-format.exe` plus cross toolchains, so `tests/test_math.cpp`
cannot run here. The identical assertions live in `plantae_selftest.h` and run ON THE DEVICE
at `GET /selftest`, returning `{ok, checks_run, checks_failed, results[]}`. Installing
MSYS2 / w64devkit / LLVM would enable the native path — the user's call, not something to do
unprompted.

**Pure math lives in `plantae_math.h`**, included by both the sketch and `tests/`:
`coherentWindowMs`, `precisionPredictWith`, `precisionDRdVWith`, `warmUpAt`, and the
`PrecisionModelKind` enum. Rule for that header: if it reads a global, touches hardware, or
needs `millis()`, it does not belong there. See [[plantae-warmup-and-window]].
