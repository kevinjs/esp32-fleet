# The app contract

An app in this repo is a directory `apps/<id>/` that satisfies four things. `aictl check` enforces all of
them, and it fails the release if any is violated.

## 1. `app.json`

The manifest. Machine-readable schema: [`app.schema.json`](../contract/app.schema.json).

```json
{
  "id": "dash",
  "name": "车载动态仪表",
  "version": "0.1.10",
  "summary": "one line for tables and aictl apps",
  "board": "esp32s3-amoled175",
  "project": "dash",
  "requires": ["display", "imu"],
  "assets": ["icon-dash@132.png"],
  "status": "experimental"
}
```

Rules that `check` verifies:

| Field | Rule |
| --- | --- |
| `id` | `^[a-z][a-z0-9-]{0,15}$`, must equal the directory name |
| `version` | `x.y.z`; `app-<id>-<version>.bin` must be ≤ 31 chars (SPIFFS object-name limit) |
| `project` | must match `project(...)` in `CMakeLists.txt`; the artifact is `build/<project>.bin` |
| `board` | must exist in `boards/<id>/board.json` |
| `requires` | every entry must be listed in that board's `capabilities` |
| `assets` | every glob must match at least one file under `assets/` |

`requires` is a hard gate — a missing capability means the app cannot run on that board at all.
`aictl matrix` prints board × app compatibility so you can see this before building.

## 2. Build system

- `CMakeLists.txt` at the app root, `main/` component, `sdkconfig.defaults`, `partitions.csv`.
- `CMakeLists.txt` must point `EXTRA_COMPONENT_DIRS` at `../../components` (or a subset of it).
- `main/idf_component.yml` must depend on the board's `bsp.component` at a compatible version.
  Prefer `project(<id> VERSION <x.y.z>)` so the artifact name never depends on `git describe`.

## 3. Partition table

`apps/<id>/partitions.csv` must be a **byte-identical** copy of `partitions/fleet.csv`:

```bash
cp partitions/fleet.csv apps/my-app/partitions.csv
```

`check` compares SHA-256. A drifting copy is how the image library and the run slots end up disagreeing
about where `storage` starts.

## 4. Runtime contract

- `boot_switch_init()` first (after NVS init, before the display) — otherwise the app cannot return to the
  selector, because the bootloader jumps straight to the slot `otadata` names and never passes through
  `factory`.
- `boot_switch_mark_boot_ok()` once the first frame is up. Without it the watchdog counts every boot as a
  failure and returns to the selector after `max_boot_attempts`.

## Release flow

```bash
python tools/aictl.py check                  # must exit 0
python tools/aictl.py build <id>
cp build/<board>/<id>.bin assets/app-<id>-<version>.bin
python tools/aictl.py pack --flash --port <port>
```

One `.bin` per id in `assets/` — move the previous version into `assets/_archive/` (the packer does not
recurse, so archived builds never enter the image and never trip the duplicate-id check).
