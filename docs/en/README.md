# esp32-fleet

**Apps are no longer firmware you flash — they are packages the board installs.**

Everything below runs on one ESP32-S3 round display (Waveshare ESP32-S3-Touch-AMOLED-1.75C, 466×466):

- **One always-present launcher** (`selector`, living in the `factory` partition, never overwritten):
  diagonal-gradient UI, status bar (Wi-Fi / clock / battery), settings page.
- **Any number of apps of any size** — each app is its own ESP-IDF project. The build artifact goes into a
  21 MB SPIFFS **image library** (`storage` partition); tapping it in the selector installs it into a run slot
  and boots it (about 2–3 s for a 700 KB app).
- **A/B run slots** — switching between the two most recent apps rewrites only `otadata` (a few bytes).
- **Hold BOOT for 3 s** always returns to the selector, and a firmware that fails to boot has an automatic
  fallback after N attempts.

Switching apps needs no recompile, no PC, and no `idf.py flash`.

中文文档：[`../README.md`](../README.md) · Design deep dives are currently Chinese-only: [`../zh/`](../zh/)

## Hardware

| Item | Value |
| --- | --- |
| Board id | `esp32s3-amoled175` |
| Model | Waveshare ESP32-S3-Touch-AMOLED-1.75C |
| SoC | ESP32-S3R8 (8 MB Octal PSRAM / 32 MB flash) |
| Display | CO5300 AMOLED 466×466 round, QSPI |
| Touch | CST9217 (I2C 0x5A) |
| IMU | QMI8658 (I2C 0x6B) |
| Audio | ES8311 speaker + ES7210 mic |

These are **facts**, and they live in exactly one place:
[`boards/esp32s3-amoled175/board.json`](../../boards/esp32s3-amoled175/board.json). Docs, scripts and skills
reference it instead of repeating numbers.

## Layout

```
platform/selector/    always-present launcher (factory, 2 MB)
apps/<id>/            one ESP-IDF project per app + app.json
boards/<board-id>/    board.json: chip, display, buttons, BSP component
components/           shared components (boot_switch / cjk_font / ui_bg / audio_player ...)
partitions/fleet.csv  the single partition table (32 MB layout)
assets/               image-library inputs: app-*.bin, icons, font, faces
tools/aictl.py        the only toolchain entry point (Python, cross-platform)
tools/*.ps1           thin Windows wrappers (flash / pack / log capture)
docs/contract/        JSON Schemas for app and board descriptors
examples/hello-app/   minimal installable app (template for `aictl new`)
labs/                 historical projects not in the v1 matrix (music, xiaozhi-ui)
```

## Quick start

Prerequisites: ESP-IDF **6.1** (component manifests require `idf >= 5.5`), with its environment exported.

```bash
git clone https://github.com/kevinjs/esp32-fleet.git
cd esp32-fleet
python tools/aictl.py doctor        # IDF_PATH / esptool / partition-table consistency
python tools/aictl.py apps          # list apps
```

Build and write straight into a run slot (**development only, not in the image library**):

```bash
python tools/aictl.py build dash
python tools/aictl.py deploy dash --slot 0 --port /dev/ttyACM0
```

Publish into the image library (**what an end user does**):

```bash
cp build/esp32s3-amoled175/dash.bin assets/app-dash-0.1.10.bin
python tools/aictl.py pack --flash --port /dev/ttyACM0
# then install it from the selector on the device
```

`aictl` parses partition offsets and size limits out of `partitions/fleet.csv` at runtime — nothing is
hard-coded, so changing the layout cannot silently desynchronise the tooling.

## Adding an app

```bash
python tools/aictl.py new my-app --name "My App"
python tools/aictl.py check my-app
```

See [`examples/hello-app`](../../examples/hello-app) for the generated skeleton. Three hard requirements:

1. **`app.json`** — the contract (id / version / required board capabilities). `aictl check` verifies it against
   the directory name, `project()` in `CMakeLists.txt`, the partition-table copy, and the BSP dependency.
2. **Link `components/boot_switch`** and call `boot_switch_init()` first; call `boot_switch_mark_boot_ok()`
   once the first frame is up. Without it the app can never return to the selector.
3. **`partitions.csv` must be a byte-identical copy of `partitions/fleet.csv`** — one source of truth, checked
   by hash.

## Four pitfalls worth knowing

1. **Never run `idf.py flash`.** It writes to `0x20000`, which is the selector. Use `aictl deploy`.
2. **`otadata` decides which slot boots.** `ota_seq` odd → `ota_0`, even → `ota_1`. Flashing `ota_0` while the
   device boots from `ota_1` "succeeds" and changes nothing. `aictl verify --port` prints the version in every
   slot plus the slot `otadata` selects.
3. **The partition table used to be duplicated** in every app. Scripts now parse `fleet.csv` at runtime; the
   per-app copies are guarded by `aictl check`.
4. **More than `LV_INV_BUF_SIZE` (32) dirty areas in one flush degrades to per-region writes** — visible as
   ghosting. Merge dirty areas (full width × narrow vertical band) or reduce their count per frame.

## License

[MIT](../../LICENSE). Managed dependencies under `components/` (LVGL, Waveshare BSP, …) keep their own licenses.
