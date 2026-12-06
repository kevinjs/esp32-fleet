#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

"""aictl - esp32-fleet 工具链入口（跨平台，只用标准库 + 可选 Pillow）。

设计分工：
  boards/<id>/board.json   客观事实（芯片、屏幕、按键、BSP 组件）
  apps/<id>/app.json       这个 app 的事实（id、版本、需要哪些板级能力）
  aictl.py                 执行（校验、构建、打包、烧录、回读）
  SKILL.md                 决策（什么时候该做什么）

约定：
  * 烧录只有一条路——本工具的 deploy，它按 partitions/fleet.csv 解析偏移并做白名单校验；
    永远不要用 idf.py flash（会把 app 写进 factory 覆盖 selector）。
  * 所有子命令都支持 --json，输出统一信封：{ok, code, command, data, errors, warnings}。
"""

import argparse
import fnmatch
import hashlib
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

try:  # Windows 控制台默认 cp936，中文日志会炸
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover - 老 Python / 被重定向
    pass

# ---------------------------------------------------------------- 错误码

E_USAGE = "E_USAGE"
E_DEPS = "E_DEPS"
E_BOARD_UNKNOWN = "E_BOARD_UNKNOWN"
E_BOARD_MISSING_CAP = "E_BOARD_MISSING_CAP"
E_CONTRACT = "E_CONTRACT"
E_BUILD = "E_BUILD"
E_FLASH = "E_FLASH"
E_PACK = "E_PACK"
E_BOOT = "E_BOOT"
E_HEALTH = "E_HEALTH"

CAPABILITIES = [
    "display", "touch", "imu", "audio_out",
    "audio_in", "wifi", "psram", "fs_storage",
]

# 允许写入的 flash 偏移（白名单）。deploy 只认这些地址。
# 0x10000(otadata) 只允许 setboot 用：它决定 bootloader 从哪个槽启动，
# 写错不会变砖（bootloader 会回落到 factory），但会一直进不了目标 app。
ALLOWED_OFFSETS = {
    0x000000,  # bootloader      （仅 layout）
    0x008000,  # partition table （仅 layout）
    0x010000,  # otadata         （仅 setboot）
    0x020000,  # factory  selector
    0x220000,  # ota_0
    0x520000,  # ota_1
    0x820000,  # storage  镜像库
}

ID_RE = re.compile(r"^[a-z][a-z0-9-]{0,15}$")
VERSION_RE = re.compile(r"^\d+\.\d+\.\d+$")
BUILD_MARKER = "Project build complete"
SPIFFS_OBJ_NAME_MAX = 31
SPI_SEC_SIZE = 0x1000
OTA_SELECT_ENTRY_SIZE = 32
ESP_OTA_IMG_VALID = 0x2


class Fail(Exception):
    """带错误码的失败，main() 负责转成信封。"""

    def __init__(self, code, message, **data):
        super().__init__(message)
        self.code = code
        self.message = message
        self.data = data


# ---------------------------------------------------------------- 基础工具

def find_root(start=None):
    """向上找带 platform/selector 的目录，作为仓库根。"""
    cur = os.path.abspath(start or os.path.dirname(os.path.abspath(__file__)))
    while True:
        if os.path.isdir(os.path.join(cur, "platform", "selector")):
            return cur
        parent = os.path.dirname(cur)
        if parent == cur:
            raise Fail(E_USAGE, "找不到仓库根（需要 platform/selector 目录）")
        cur = parent


def read_json(path):
    with open(path, "r", encoding="utf-8-sig") as fp:
        return json.load(fp)


def write_json(path, obj, indent=2):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fp:
        json.dump(obj, fp, ensure_ascii=False, indent=indent)
        fp.write("\n")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def human_size(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return "%.1f %s" % (n, unit) if unit != "B" else "%d B" % n
        n /= 1024.0


# ---------------------------------------------------------------- 分区表

def load_partitions(root):
    """解析 partitions/fleet.csv -> {name: {type, subtype, offset, size}}。"""
    path = os.path.join(root, "partitions", "fleet.csv")
    if not os.path.isfile(path):
        raise Fail(E_CONTRACT, "找不到分区表 partitions/fleet.csv")
    parts = {}
    with open(path, "r", encoding="utf-8") as fp:
        for line in fp:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            fields = [f.strip() for f in line.split(",")]
            if len(fields) < 5:
                continue
            name, ptype, subtype, offset, size = fields[:5]
            parts[name] = {
                "type": ptype,
                "subtype": subtype,
                "offset": int(offset, 16),
                "size": int(size, 16),
            }
    return parts


def slot_partition(slot):
    return {"0": "ota_0", "1": "ota_1", "selector": "factory"}.get(str(slot))


# ---------------------------------------------------------------- 板卡与 app

def list_boards(root):
    base = os.path.join(root, "boards")
    out = []
    if not os.path.isdir(base):
        return out
    for name in sorted(os.listdir(base)):
        path = os.path.join(base, name, "board.json")
        if os.path.isfile(path):
            out.append(read_json(path))
    return out


def load_board(root, board_id):
    path = os.path.join(root, "boards", str(board_id), "board.json")
    if not os.path.isfile(path):
        known = ", ".join(b["id"] for b in list_boards(root)) or "（无）"
        raise Fail(E_BOARD_UNKNOWN,
                   "未知板卡 %s；可用：%s" % (board_id, known),
                   board=board_id)
    return read_json(path)


def list_apps(root):
    base = os.path.join(root, "apps")
    out = []
    if not os.path.isdir(base):
        return out
    for name in sorted(os.listdir(base)):
        path = os.path.join(base, name, "app.json")
        if not os.path.isfile(path):
            continue
        app = read_json(path)
        app["_dir"] = os.path.join(base, name)
        app["_dirname"] = name
        out.append(app)
    return out


def load_app(root, app_id):
    apps = {a["id"]: a for a in list_apps(root)}
    if app_id not in apps:
        raise Fail(E_USAGE, "未知 app %s；可用：%s" % (app_id, ", ".join(sorted(apps))))
    return apps[app_id]


# ---------------------------------------------------------------- 契约校验

def cmake_project_info(app_dir):
    """从 CMakeLists.txt 取 project(<name> [VERSION x.y.z])。"""
    path = os.path.join(app_dir, "CMakeLists.txt")
    if not os.path.isfile(path):
        return None, None
    text = open(path, "r", encoding="utf-8", errors="replace").read()
    m = re.search(r"^\s*project\s*\(\s*([A-Za-z0-9_\-]+)(?:\s+VERSION\s+([0-9.]+))?",
                  text, re.MULTILINE)
    if not m:
        return None, None
    return m.group(1), m.group(2)


def check_app(root, app, boards):
    errors = []
    warnings = []
    app_id = app.get("id", "?")
    app_dir = app["_dir"]

    # --- 必填字段 ---
    for key in ("id", "name", "version", "board", "project"):
        if not app.get(key):
            errors.append({"path": key, "msg": "缺少必填字段"})

    if not ID_RE.match(str(app_id)):
        errors.append({"path": "id", "msg": "id 必须小写字母开头、只含小写字母/数字/连字符、≤16 字符：" + str(app_id)})
    if app_id != app["_dirname"]:
        errors.append({"path": "id", "msg": "app.json 的 id（%s）与目录名（%s）不一致" % (app_id, app["_dirname"])})

    version = str(app.get("version", ""))
    if not VERSION_RE.match(version):
        errors.append({"path": "version", "msg": "必须是 x.y.z 形式：" + version})
    else:
        bin_name = "app-%s-%s.bin" % (app_id, version)
        if len(bin_name) > SPIFFS_OBJ_NAME_MAX:
            errors.append({
                "path": "version",
                "msg": "镜像名 %s 长 %d 字符，超过 SPIFFS 上限 %d" % (bin_name, len(bin_name), SPIFFS_OBJ_NAME_MAX),
            })

    # --- 目录结构 ---
    for rel in ("CMakeLists.txt", "main", "partitions.csv", "sdkconfig.defaults"):
        if not os.path.exists(os.path.join(app_dir, rel)):
            errors.append({"path": rel, "msg": "缺少文件/目录"})

    # --- 工程名 ---
    proj, proj_ver = cmake_project_info(app_dir)
    if proj is None:
        warnings.append({"path": "CMakeLists.txt", "msg": "没找到 project(...) 声明"})
    else:
        if proj != app.get("project"):
            errors.append({
                "path": "project",
                "msg": "app.json 写的是 %s，CMakeLists.txt 里是 %s" % (app.get("project"), proj),
            })
        if proj_ver and proj_ver != version:
            errors.append({
                "path": "version",
                "msg": "app.json=%s 与 CMakeLists project(VERSION %s) 不一致；版本只在 app.json 改" % (version, proj_ver),
            })

    # --- 分区表必须与统一表逐字节一致 ---
    app_parts = os.path.join(app_dir, "partitions.csv")
    ref_parts = os.path.join(root, "partitions", "fleet.csv")
    if os.path.isfile(app_parts) and os.path.isfile(ref_parts):
        if sha256_file(app_parts) != sha256_file(ref_parts):
            errors.append({
                "path": "partitions.csv",
                "msg": "与 partitions/fleet.csv 不一致；拷贝命令：cp partitions/fleet.csv <app>/partitions.csv",
            })

    # --- 板级能力 ---
    board_id = app.get("board")
    board = boards.get(board_id) if board_id else None
    if board_id and board is None:
        errors.append({"path": "board", "msg": "未知板卡：" + str(board_id)})
    if board is not None:
        caps = set(board.get("capabilities", []))
        for req in app.get("requires", []) or []:
            if req not in CAPABILITIES:
                errors.append({"path": "requires", "msg": "未知能力：" + str(req)})
            elif req not in caps:
                errors.append({
                    "path": "requires",
                    "msg": "板卡 %s 没有能力 %s（该 app 装不上去）" % (board_id, req),
                    "code": E_BOARD_MISSING_CAP,
                })
        # BSP 组件必须出现在 app 的依赖里
        bsp = (board.get("bsp") or {}).get("component")
        dep_file = os.path.join(app_dir, "main", "idf_component.yml")
        if bsp and os.path.isfile(dep_file):
            dep_text = open(dep_file, "r", encoding="utf-8", errors="replace").read()
            if bsp not in dep_text:
                errors.append({
                    "path": "main/idf_component.yml",
                    "msg": "没声明板级支持包 %s（板卡 %s 要求）" % (bsp, board_id),
                })
        elif bsp:
            warnings.append({"path": "main/idf_component.yml", "msg": "文件不存在，无法校验 BSP 依赖"})

    # --- 素材 ---
    assets_dir = os.path.join(root, "assets")
    for pattern in app.get("assets", []) or []:
        hits = []
        if os.path.isdir(assets_dir):
            for dirpath, _dirnames, filenames in os.walk(assets_dir):
                for fn in filenames:
                    rel = os.path.relpath(os.path.join(dirpath, fn), assets_dir).replace("\\", "/")
                    if fnmatch.fnmatch(rel, pattern):
                        hits.append(rel)
        if not hits:
            errors.append({"path": "assets", "msg": "assets/ 里找不到素材：" + pattern})

    # --- 文档 ---
    doc = app.get("docs", "README.md")
    if doc and not os.path.isfile(os.path.join(app_dir, doc)):
        warnings.append({"path": "docs", "msg": "文档不存在：" + doc})

    return errors, warnings


def run_check(root, app_ids=None):
    boards = {b["id"]: b for b in list_boards(root)}
    apps = list_apps(root)
    if app_ids:
        wanted = set(app_ids)
        apps = [a for a in apps if a.get("id") in wanted]
        missing = wanted - {a.get("id") for a in apps}
        if missing:
            raise Fail(E_USAGE, "未知 app：" + ", ".join(sorted(missing)))

    results = []
    all_errors = []
    all_warnings = []

    # 全局：id 重复、板卡自洽
    seen = {}
    for app in apps:
        seen.setdefault(app.get("id"), []).append(app["_dirname"])
    for app_id, dirs in seen.items():
        if len(dirs) > 1:
            all_errors.append({"path": "apps", "msg": "id 重复：%s 出现在 %s" % (app_id, dirs)})

    for board in boards.values():
        pt = board.get("partition_table")
        if pt and not os.path.isfile(os.path.join(root, pt)):
            all_errors.append({"path": "boards/%s/board.json" % board["id"], "msg": "partition_table 指向不存在的文件：" + str(pt)})

    # 共享字库是本地生成物（2MB，不进仓库）：缺了不影响构建，但中文会显示成方块
    assets_dir = os.path.join(root, "assets")
    has_font = False
    if os.path.isdir(assets_dir):
        has_font = any(fnmatch.fnmatch(f, "font-*.ttf") for f in os.listdir(assets_dir))
    if not has_font:
        all_warnings.append({
            "path": "assets/font-*.ttf",
            "msg": "镜像库里没有中文字库（本地生成，不入库）：python apps/xiaozhi/scripts/gen_cjk_font.py",
        })

    for app in apps:
        errs, warns = check_app(root, app, boards)
        results.append({
            "id": app.get("id"),
            "ok": not errs,
            "errors": errs,
            "warnings": warns,
        })
        all_errors.extend(errs)
        all_warnings.extend(warns)

    return {
        "ok": not all_errors,
        "apps": results,
        "errors": all_errors,
        "warnings": all_warnings,
    }


# ---------------------------------------------------------------- IDF 环境

def idf_python():
    """优先用 IDF 自己的 venv python，避免系统 python 缺依赖。"""
    env_path = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_path:
        cand = (os.path.join(env_path, "Scripts", "python.exe") if os.name == "nt"
                else os.path.join(env_path, "bin", "python"))
        if os.path.isfile(cand):
            return cand
    return sys.executable


def idf_script(root=None):
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        raise Fail(E_DEPS, "IDF_PATH 未设置。先运行 ESP-IDF 的 export 脚本（Windows: export.ps1；Linux/macOS: export.sh）")
    script = os.path.join(idf_path, "tools", "idf.py")
    if not os.path.isfile(script):
        raise Fail(E_DEPS, "找不到 idf.py：" + script)
    return script


def run_streaming(cmd, cwd=None, tail_lines=40):
    """跑命令并把输出实时转出，同时留一份用来判断结果。"""
    proc = subprocess.Popen(
        cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace", bufsize=1,
    )
    lines = []
    assert proc.stdout is not None
    for line in proc.stdout:
        lines.append(line.rstrip("\n"))
        print(line, end="")
    proc.wait()
    return proc.returncode, lines


def do_build(root, app, board_id, verbose):
    app_dir = app["_dir"]
    app_id = app["id"]
    script = idf_script()
    py = idf_python()

    attempts = 0
    max_attempts = 5
    while True:
        attempts += 1
        cmd = [py, script, "-C", app_dir, "build"]
        code, lines = run_streaming(cmd)
        joined = "\n".join(lines)
        ok = BUILD_MARKER in joined and code == 0
        if ok:
            break
        # ldgen 偶发 IndexError（符号表为空时崩溃），重试即可
        if "IndexError" in joined and "ldgen" in joined and attempts < max_attempts:
            print("[aictl] ldgen IndexError，重试 %d/%d ..." % (attempts, max_attempts - 1))
            time.sleep(1)
            continue
        tail = "\n".join(lines[-20:])
        raise Fail(E_BUILD, "构建失败：%s（退出码 %d）" % (app_id, code), tail=tail, attempts=attempts)

    # 产出统一落到 build/<board>/<id>.bin
    src_bin = os.path.join(app_dir, "build", "%s.bin" % app.get("project", app_id))
    if not os.path.isfile(src_bin):
        raise Fail(E_BUILD, "构建完成但找不到产物：" + src_bin)
    out_dir = os.path.join(root, "build", board_id)
    os.makedirs(out_dir, exist_ok=True)
    dst = os.path.join(out_dir, "%s.bin" % app_id)
    shutil.copy2(src_bin, dst)

    return {
        "id": app_id,
        "version": app.get("version"),
        "attempts": attempts,
        "artifact": os.path.relpath(dst, root).replace("\\", "/"),
        "size": os.path.getsize(dst),
        "sha256": sha256_file(dst)[:12],
    }


# ---------------------------------------------------------------- 烧录

def resolve_port(board, port):
    if port:
        return port
    defaults = ((board or {}).get("tools") or {}).get("port_default") or {}
    return defaults.get(sys.platform)


def esptool_cmd(esptool_args):
    return [idf_python(), "-m", "esptool"] + esptool_args


def do_deploy(root, board, bin_path, slot, port, dry_run=False):
    parts = load_partitions(root)
    if not os.path.isfile(bin_path):
        raise Fail(E_FLASH, "镜像不存在：" + bin_path)

    size = os.path.getsize(bin_path)
    baud = ((board or {}).get("tools") or {}).get("flash_baud") or 921600
    chip = (board or {}).get("chip") or "esp32s3"

    if slot == "layout":
        build_dir = os.path.dirname(os.path.abspath(bin_path))
        boot = os.path.join(build_dir, "bootloader", "bootloader.bin")
        table = os.path.join(build_dir, "partition_table", "partition-table.bin")
        for p in (boot, table):
            if not os.path.isfile(p):
                raise Fail(E_FLASH, "找不到 %s，先完整构建一次" % p)
        writes = [(0x0, boot), (0x8000, table)]
    else:
        part_name = slot_partition(slot)
        if part_name is None:
            raise Fail(E_USAGE, "slot 只能是 0 / 1 / selector / layout")
        part = parts.get(part_name)
        if part is None:
            raise Fail(E_FLASH, "fleet.csv 里没有分区 " + part_name)
        if size > part["size"]:
            raise Fail(E_FLASH,
                       "镜像 %s（%d B）超过 %s 分区（%d B）" % (
                           os.path.basename(bin_path), size, part_name, part["size"]),
                       size=size, limit=part["size"])
        writes = [(part["offset"], bin_path)]

    for offset, path in writes:
        if offset not in ALLOWED_OFFSETS:
            raise Fail(E_FLASH, "偏移 0x%x 不在白名单内，拒绝写入" % offset)

    plan = []
    base = ["--chip", chip]
    if port:
        base += ["-p", port]
    base += ["-b", str(baud), "--before", "default-reset", "--after", "hard-reset"]
    for offset, path in writes:
        plan.append({"offset": "0x%x" % offset, "file": os.path.basename(path), "size": os.path.getsize(path)})

    if dry_run:
        cmd = esptool_cmd(base + ["write-flash"] + [x for off, p in writes for x in ("0x%x" % off, p)])
        return {"dry_run": True, "chip": chip, "port": port, "writes": plan, "cmd": cmd}

    if not port:
        raise Fail(E_FLASH, "没有串口。用 --port 指定（例如 Windows: COM3，Linux: /dev/ttyACM0）")

    esptool_args = base
    if any(off == 0x0 for off, _ in writes):
        # layout：一次 write-flash 同时写 bootloader 与分区表
        esptool_args += ["write-flash"]
        for offset, path in writes:
            esptool_args += ["0x%x" % offset, path]
    else:
        esptool_args += ["write-flash", "0x%x" % writes[0][0], writes[0][1]]

    code, lines = run_streaming(esptool_cmd(esptool_args))
    if code != 0:
        raise Fail(E_FLASH, "烧录失败（退出码 %d）" % code,
                   tail="\n".join(lines[-20:]))
    return {"dry_run": False, "writes": plan}


# ---------------------------------------------------------------- 回读

APP_DESC_MAGIC = 0xABCD5432


def parse_app_desc(blob):
    """esp_app_desc_t 位于镜像偏移 0x20 处（含扩展头时）。

    字段布局（esp_app_format.h）：magic 0x00 / version 0x10 / project_name 0x30 /
    time 0x50 / date 0x60 / idf_ver 0x70 / app_elf_sha256 0x90。
    """
    for off in (0x20, 0x0):
        if len(blob) < off + 0x100:
            continue
        magic = struct.unpack_from("<I", blob, off)[0]
        if magic != APP_DESC_MAGIC:
            continue
        version = blob[off + 0x10:off + 0x30].split(b"\x00")[0].decode("utf-8", "replace")
        project = blob[off + 0x30:off + 0x50].split(b"\x00")[0].decode("utf-8", "replace")
        time_s = blob[off + 0x50:off + 0x60].split(b"\x00")[0].decode("utf-8", "replace")
        date_s = blob[off + 0x60:off + 0x70].split(b"\x00")[0].decode("utf-8", "replace")
        idf_ver = blob[off + 0x70:off + 0x90].split(b"\x00")[0].decode("utf-8", "replace")
        return {"project": project, "version": version, "idf": idf_ver,
                "time": time_s, "date": date_s,
                "elf": blob[off + 0x90:off + 0xB0].hex()}
    return None


def parse_otadata(blob):
    """otadata 两条记录各 32 字节，分别位于扇区 0 与扇区 0x1000 的开头。

    布局：ota_seq(u32) / ota_partition_label[20] / ota_state(u32) / crc(u32)。
    crc = esp_rom_crc32_le(0xFFFFFFFF, &ota_seq, 4)，只覆盖那 4 字节。
    """
    entries = []
    for i in range(2):
        entries.append(struct.unpack_from("<I", blob, i * SPI_SEC_SIZE)[0])
    valid = [s for s in entries if s not in (0, 0xFFFFFFFF)]
    if not valid:
        return {"entries": entries, "boot_slot": None, "note": "otadata 为空，bootloader 会启动 factory(selector)"}
    seq = max(valid)
    # bootloader 的 index = (seq - 1) % 槽数，两个 OTA 槽时：奇数 -> ota_0，偶数 -> ota_1
    slot = "ota_0" if seq % 2 == 1 else "ota_1"
    return {"entries": entries, "seq": seq, "boot_slot": slot, "offset": "0x%x" % (0x10000)}


def _crc32_le_table():
    table = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0xEDB88320 if c & 1 else c >> 1
        table.append(c)
    return table


_CRC32_LE = _crc32_le_table()


def crc32_le(crc, data):
    """与 esp_rom_crc32_le 完全一致：首尾各取反一次，crc 传上一轮的最终值。

    所以 esp_rom_crc32_le(0xFFFFFFFF, b) == zlib.crc32(b)，
    esp_rom_crc32_le(0, b) == zlib.crc32(b, 0)。
    """
    crc = (~crc) & 0xFFFFFFFF
    for byte in data:
        crc = _CRC32_LE[(crc ^ byte) & 0xFF] ^ (crc >> 8)
    return (~crc) & 0xFFFFFFFF


def otadata_blob(seq):
    """生成 0x2000 的 otadata：seq 有效时写扇区 0 的第一条记录，其余填 0xFF。

    seq=0 表示清空（0xFF），bootloader 会回落到 factory(selector)。
    """
    blob = bytearray(b"\xFF" * (2 * SPI_SEC_SIZE))
    if not seq:
        return bytes(blob)
    head = struct.pack("<I", seq) + b"\x00" * 20 + struct.pack("<I", ESP_OTA_IMG_VALID)
    crc = crc32_le(0xFFFFFFFF, struct.pack("<I", seq))
    blob[0:OTA_SELECT_ENTRY_SIZE] = head + struct.pack("<I", crc)
    return bytes(blob)


def do_setboot(root, board, slot_name, port, dry_run=False):
    """改 otadata，让 bootloader 下次从指定槽启动。

    slot 0 -> ota_0（seq=1，奇数），slot 1 -> ota_1（seq=2，偶数），
    selector -> 清空 otadata，回落到 factory。
    """
    parts = load_partitions(root)
    part = parts.get("otadata")
    if part is None:
        raise Fail(E_FLASH, "fleet.csv 里没有 otadata 分区")
    seq = {"0": 1, "1": 2, "selector": 0}.get(str(slot_name))
    if seq is None:
        raise Fail(E_USAGE, "setboot 只支持 0 / 1 / selector")
    target = "ota_0" if seq == 1 else ("ota_1" if seq == 2 else "factory(selector)")

    blob = otadata_blob(seq)
    baud = ((board or {}).get("tools") or {}).get("flash_baud") or 921600
    chip = (board or {}).get("chip") or "esp32s3"
    cmd = esptool_cmd(["--chip", chip] + (["-p", port] if port else []) +
                      ["-b", str(baud), "--before", "default-reset", "--after", "hard-reset",
                       "write-flash", "0x%x" % part["offset"], "<otadata>"])
    plan = {"offset": "0x%x" % part["offset"], "seq": seq, "boot_slot": target, "size": len(blob)}

    if dry_run:
        return {"dry_run": True, "chip": chip, "port": port, "writes": [plan], "cmd": cmd}
    if not port:
        raise Fail(E_FLASH, "没有串口。用 --port 指定（例如 Windows: COM3，Linux: /dev/ttyACM0）")

    tmp = tempfile.mktemp(suffix=".bin")
    with open(tmp, "wb") as fp:
        fp.write(blob)
    try:
        code, lines = run_streaming(esptool_cmd(["--chip", chip, "-p", port, "-b", str(baud),
                                                 "--before", "default-reset", "--after", "hard-reset",
                                                 "write-flash", "0x%x" % part["offset"], tmp]))
    finally:
        if os.path.isfile(tmp):
            os.unlink(tmp)
    if code != 0:
        raise Fail(E_FLASH, "写 otadata 失败（退出码 %d）" % code, tail="\n".join(lines[-20:]))
    return {"dry_run": False, "writes": [plan]} 


def read_flash(root, board, port, offset, size):
    tmp = tempfile.mktemp(suffix=".bin")
    baud = ((board or {}).get("tools") or {}).get("flash_baud") or 921600
    chip = (board or {}).get("chip") or "esp32s3"
    cmd = esptool_cmd(["--chip", chip, "-p", port, "-b", str(baud),
                       "--before", "default-reset", "--after", "hard-reset",
                       "read-flash", "0x%x" % offset, "0x%x" % size, tmp])
    code, lines = run_streaming(cmd)
    if code != 0 or not os.path.isfile(tmp):
        raise Fail(E_FLASH, "读 flash 失败（偏移 0x%x）" % offset, tail="\n".join(lines[-10:]))
    with open(tmp, "rb") as fp:
        blob = fp.read()
    os.unlink(tmp)
    return blob


def do_verify(root, board, port):
    parts = load_partitions(root)
    otadata = parse_otadata(read_flash(root, board, port, parts["otadata"]["offset"], 0x2000))
    found = {}
    for name in ("factory", "ota_0", "ota_1"):
        part = parts.get(name)
        if not part:
            continue
        desc = parse_app_desc(read_flash(root, board, port, part["offset"], 0x4000))
        found[name] = desc
    return {"otadata": otadata, "slots": found}


# ---------------------------------------------------------------- 打包镜像库

def lvgl_header(size, stride):
    """lv_image_header_t：12 字节，小端。magic=0x19 cf=ARGB8888 flags=0 w h stride。"""
    return bytes([0x19, 0x10, 0x00, 0x00,
                  size & 0xFF, (size >> 8) & 0xFF,
                  size & 0xFF, (size >> 8) & 0xFF,
                  stride & 0xFF, (stride >> 8) & 0xFF,
                  0x00, 0x00])


def png_to_lvgl(png_path, out_path, size, fill=False, frame_frac=1.0, bbox_crop=False):
    """PNG -> LVGL ARGB8888 二进制（BGRA 字节序）。需要 Pillow。"""
    from PIL import Image  # 延迟导入，缺库时给友好错误

    img = Image.open(png_path).convert("RGBA")

    if bbox_crop:
        bbox = img.getchannel("A").point(lambda a: 255 if a > 16 else 0).getbbox()
        if bbox:
            img = img.crop(bbox)

    canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    if fill:
        scale = max(size / img.width, size / img.height)
    else:
        inner = size * frame_frac
        scale = min(inner / img.width, inner / img.height)
    w = max(1, int(round(img.width * scale)))
    h = max(1, int(round(img.height * scale)))
    resized = img.resize((w, h), Image.LANCZOS)
    canvas.alpha_composite(resized, ((size - w) // 2, (size - h) // 2))

    with open(out_path, "wb") as fp:
        fp.write(lvgl_header(size, size * 4))
        fp.write(canvas.tobytes("raw", "BGRA"))
    return os.path.getsize(out_path)


def do_pack(root, board, source_dir, out_path, do_flash, port, dry_run=False):
    source_dir = source_dir or os.path.join(root, "assets")
    parts = load_partitions(root)
    storage = parts.get("storage")
    if storage is None:
        raise Fail(E_CONTRACT, "fleet.csv 里没有 storage 分区")

    if not os.path.isdir(source_dir):
        raise Fail(E_USAGE, "镜像源目录不存在：" + source_dir)

    have_pil = True
    try:
        import PIL  # noqa: F401
    except Exception:
        have_pil = False

    stage = tempfile.mkdtemp(prefix="fleet_stage_")
    entries = []
    extras = []
    faces = []

    # 图标源
    icon_src = {}
    for fn in sorted(os.listdir(source_dir)):
        if not fn.lower().endswith(".png") or not fn.startswith("icon-"):
            continue
        base = fn[:-4]
        m = re.match(r"^icon-(?P<id>.+?)@(?P<px>\d+)$", base)
        if m:
            icon_src[m.group("id")] = {"path": os.path.join(source_dir, fn),
                                       "px": int(m.group("px")), "fill": True}
        else:
            m = re.match(r"^icon-(?P<id>.+)$", base)
            if m:
                icon_src[m.group("id")] = {"path": os.path.join(source_dir, fn),
                                           "px": 88, "fill": False}

    bins = sorted(f for f in os.listdir(source_dir) if fnmatch.fnmatch(f, "app-*.bin"))
    for fn in bins:
        if len(fn) > SPIFFS_OBJ_NAME_MAX:
            raise Fail(E_CONTRACT, "文件名过长（%d 字符，上限 %d）：%s" % (len(fn), SPIFFS_OBJ_NAME_MAX, fn))
        m = re.match(r"^app-(?P<id>.+)-(?P<ver>\d+(\.\d+)*)\.bin$", fn)
        app_id, version = (m.group("id"), m.group("ver")) if m else (fn[4:-4], "0.0.0")
        entry = {
            "id": app_id,
            "name": app_id,
            "version": version,
            "bin": fn,
            "size": os.path.getsize(os.path.join(source_dir, fn)),
            "sha256": sha256_file(os.path.join(source_dir, fn)),
            "icon": ("icon-%s.bin" % app_id) if app_id in icon_src else "",
            "iconPng": icon_src.get(app_id, {}).get("path", ""),
            "iconPx": icon_src.get(app_id, {}).get("px", 0),
            "iconFill": icon_src.get(app_id, {}).get("fill", False),
        }
        entries.append(entry)

    dup = {}
    for e in entries:
        dup.setdefault(e["id"], 0)
        dup[e["id"]] += 1
    repeated = [k for k, v in dup.items() if v > 1]
    if repeated:
        raise Fail(E_CONTRACT, "存在重复 app id（同 id 只能留一份 .bin，旧版挪进 assets/_archive/）：" + ", ".join(repeated))

    for fn in sorted(os.listdir(source_dir)):
        if fnmatch.fnmatch(fn, "font-*.ttf") or fnmatch.fnmatch(fn, "music-*.wav"):
            if len(fn) > SPIFFS_OBJ_NAME_MAX:
                raise Fail(E_CONTRACT, "文件名过长：" + fn)
            extras.append({"name": fn, "size": os.path.getsize(os.path.join(source_dir, fn)),
                           "sha256": sha256_file(os.path.join(source_dir, fn))})

    need_png = bool(icon_src) or os.path.isdir(os.path.join(source_dir, "faces"))
    if need_png and not have_pil:
        if os.name == "nt" and not dry_run:
            # Windows 上退回到久经考验的 PowerShell 实现（System.Drawing，无需 Pillow）
            ps1 = os.path.join(root, "tools", "pack_storage.ps1")
            cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", ps1,
                   "-SourceDir", source_dir, "-OutDir", os.path.dirname(out_path) or root]
            if do_flash and port:
                cmd += ["-Flash", "-Port", port]
            print("[aictl] 未安装 Pillow，改用 tools/pack_storage.ps1")
            code, lines = run_streaming(cmd)
            if code != 0:
                raise Fail(E_DEPS, "pack_storage.ps1 失败（退出码 %d）" % code)
            return {"via": "pack_storage.ps1", "out": os.path.relpath(
                os.path.join(os.path.dirname(out_path) or root, "storage.bin"), root)}
        raise Fail(E_DEPS, "需要 Pillow 转换 PNG 图标/表情：pip install pillow")

    # 复制 app 镜像与共享资源
    for e in entries:
        shutil.copy2(os.path.join(source_dir, e["bin"]), stage)
        if e["icon"]:
            png_to_lvgl(e["iconPng"], os.path.join(stage, e["icon"]), e["iconPx"], fill=e["iconFill"])
    # 没有对应 app 的图标（例如设置格）
    for icon_id, src in sorted(icon_src.items()):
        if any(e["id"] == icon_id for e in entries):
            continue
        bin_name = "icon-%s.bin" % icon_id
        if len(bin_name) > SPIFFS_OBJ_NAME_MAX:
            raise Fail(E_CONTRACT, "图标名过长：" + bin_name)
        png_to_lvgl(src["path"], os.path.join(stage, bin_name), src["px"], fill=src["fill"])

    for x in extras:
        shutil.copy2(os.path.join(source_dir, x["name"]), stage)

    face_dir = os.path.join(source_dir, "faces")
    if os.path.isdir(face_dir):
        for fn in sorted(os.listdir(face_dir)):
            if not fnmatch.fnmatch(fn, "face-*.png"):
                continue
            bin_name = fn[:-4] + ".bin"
            if len(bin_name) > SPIFFS_OBJ_NAME_MAX:
                raise Fail(E_CONTRACT, "表情文件名过长：" + bin_name)
            png_to_lvgl(os.path.join(face_dir, fn), os.path.join(stage, bin_name),
                        192, fill=False, frame_frac=0.94, bbox_crop=True)
            faces.append({"name": fn[:-4], "bin": bin_name,
                          "size": os.path.getsize(os.path.join(stage, bin_name)),
                          "sha256": sha256_file(os.path.join(stage, bin_name))})

    part_tag = sha256_file(os.path.join(root, "partitions", "fleet.csv"))[:8] \
        if os.path.isfile(os.path.join(root, "partitions", "fleet.csv")) else "unknown"

    manifest = {
        "version": 1,
        "partition_table": part_tag,
        "generated": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "apps": [{k: e[k] for k in ("id", "name", "version", "bin", "size", "sha256", "icon")} for e in entries],
        "resources": extras,
        "faces": faces,
    }
    write_json(os.path.join(stage, "manifest.json"), manifest)

    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    spiffsgen = os.path.join(os.environ.get("IDF_PATH", ""), "components", "spiffs", "spiffsgen.py")
    if not os.path.isfile(spiffsgen):
        raise Fail(E_DEPS, "找不到 spiffsgen.py（IDF_PATH=%s）" % os.environ.get("IDF_PATH"))
    cmd = [idf_python(), spiffsgen,
           "--page-size", "512", "--block-size", "4096",
           "--obj-name-len", "32", "--meta-len", "4",
           str(storage["size"]), stage, out_path]
    code, lines = run_streaming(cmd)
    if code != 0:
        raise Fail(E_PACK, "spiffsgen 失败（退出码 %d）" % code, tail="\n".join(lines[-10:]))

    shutil.rmtree(stage, ignore_errors=True)
    result = {
        "via": "python",
        "out": os.path.relpath(out_path, root).replace("\\", "/"),
        "size": os.path.getsize(out_path),
        "partition_table": part_tag,
        "apps": [{"id": e["id"], "version": e["version"], "size": e["size"]} for e in entries],
        "faces": len(faces),
    }

    if do_flash:
        if dry_run:
            result["flash"] = do_deploy(root, board, out_path, "storage", port, dry_run=True)
        else:
            result["flash"] = deploy_to_storage(root, board, out_path, port, storage)
    return result


def deploy_to_storage(root, board, bin_path, port, storage):
    """storage 走白名单内的 0x820000；复用 deploy 的校验与命令拼装。"""
    if storage["offset"] not in ALLOWED_OFFSETS:
        raise Fail(E_FLASH, "storage 偏移不在白名单")
    baud = ((board or {}).get("tools") or {}).get("flash_baud") or 921600
    chip = (board or {}).get("chip") or "esp32s3"
    if not port:
        raise Fail(E_FLASH, "没有串口，用 --port 指定")
    cmd = esptool_cmd(["--chip", chip, "-p", port, "-b", str(baud),
                       "--before", "default-reset", "--after", "hard-reset",
                       "write-flash", "0x%x" % storage["offset"], bin_path])
    code, lines = run_streaming(cmd)
    if code != 0:
        raise Fail(E_FLASH, "写 storage 失败（退出码 %d）" % code, tail="\n".join(lines[-10:]))
    return {"offset": "0x%x" % storage["offset"], "size": os.path.getsize(bin_path)}


# ---------------------------------------------------------------- doctor

def do_doctor(root):
    checks = []

    def add(name, ok, detail="", hint=""):
        checks.append({"name": name, "ok": ok, "detail": detail, "hint": hint})

    add("python", sys.version_info >= (3, 8),
        platform.python_version(), "需要 Python 3.8+")
    idf_path = os.environ.get("IDF_PATH")
    add("IDF_PATH", bool(idf_path), idf_path or "未设置",
        "先 source ESP-IDF 的 export 脚本")
    add("idf.py", bool(idf_path) and os.path.isfile(os.path.join(idf_path or "", "tools", "idf.py")),
        "存在" if idf_path else "—")
    add("spiffsgen.py",
        bool(idf_path) and os.path.isfile(os.path.join(idf_path, "components", "spiffs", "spiffsgen.py")),
        "存在" if idf_path else "—")
    try:
        import esptool  # noqa: F401
        add("esptool", True, "已安装")
    except Exception:
        add("esptool", False, "未安装", "python -m pip install esptool（或使用 IDF venv）")
    try:
        import PIL  # noqa: F401
        add("pillow", True, "已安装（aictl pack 用 Python 路径）")
    except Exception:
        add("pillow", False, "未安装",
            "pip install pillow；Windows 上 aictl pack 会自动退回 pack_storage.ps1")
    add("git", shutil.which("git") is not None, shutil.which("git") or "未找到")

    # 分区表一致性
    try:
        parts = load_partitions(root)
        ref = os.path.join(root, "partitions", "fleet.csv")
        ref_hash = sha256_file(ref)
        drift = []
        for app in list_apps(root):
            p = os.path.join(app["_dir"], "partitions.csv")
            if os.path.isfile(p) and sha256_file(p) != ref_hash:
                drift.append(app["id"])
        add("分区表副本", not drift,
            "全部一致" if not drift else "不一致：" + ", ".join(drift),
            "cp partitions/fleet.csv apps/<id>/partitions.csv")
        add("storage 分区", "storage" in parts,
            "0x%x (%s)" % (parts["storage"]["offset"], human_size(parts["storage"]["size"])) if "storage" in parts else "缺失")
    except Fail as exc:
        add("分区表", False, exc.message)

    # 串口（可选）
    ports = []
    try:
        from serial.tools import list_ports  # pyserial 通常随 IDF 装好
        ports = [(p.device, p.description) for p in list_ports.comports()]
    except Exception:
        pass
    add("串口", True, ", ".join(p[0] for p in ports) if ports else "未检测到（不影响构建）")

    return {"ok": all(c["ok"] for c in checks if c["name"] not in ("串口",)), "checks": checks}


# ---------------------------------------------------------------- 输出

def print_table(rows, headers):
    widths = [len(h) for h in headers]
    for row in rows:
        for i, cell in enumerate(row):
            widths[i] = max(widths[i], len(str(cell)))
    line = "  ".join(h.ljust(widths[i]) for i, h in enumerate(headers))
    print(line)
    print("  ".join("-" * w for w in widths))
    for row in rows:
        print("  ".join(str(c).ljust(widths[i]) for i, c in enumerate(row)))


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="aictl", description="esp32-fleet 工具链（构建 / 打包 / 烧录 / 校验）")
    parser.add_argument("--root", help="仓库根（默认自动向上查找）")
    parser.add_argument("--json", action="store_true", help="输出统一 JSON 信封")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("boards", help="列出板卡")
    p_new = sub.add_parser("new", help="从 examples/hello-app 脚手架一个新 app")
    p_new.add_argument("app", help="新 app 的 id（小写字母开头，≤16 字符）")
    p_new.add_argument("--name", help="显示名，默认用 id")
    p_new.add_argument("--version", default="0.1.0", help="初始版本，默认 0.1.0")
    p_new.add_argument("--board", default="esp32s3-amoled175", help="目标板卡")
    p_new.add_argument("--force", action="store_true", help="目标目录已存在时覆盖")
    p_apps = sub.add_parser("apps", help="列出 app")
    p_apps.add_argument("--board", help="只看这块板卡能不能跑")
    p_matrix = sub.add_parser("matrix", help="板卡 × app 兼容矩阵")
    p_matrix.add_argument("--board", help="只看这块板卡")

    p_check = sub.add_parser("check", help="契约校验（失败阻断发布）")
    p_check.add_argument("app", nargs="*", help="app id；留空 = 全部")

    p_build = sub.add_parser("build", help="构建 app（不要用 idf.py flash）")
    p_build.add_argument("app", help="app id，或 all")
    p_build.add_argument("--board", help="目标板卡（默认取 app.json 里的）")

    p_deploy = sub.add_parser("deploy", help="唯一烧录路径")
    p_deploy.add_argument("app", nargs="?", help="app id（写运行槽）")
    p_deploy.add_argument("--bin", help="直接指定镜像（与 app 二选一）")
    p_deploy.add_argument("--slot", default="0", help="0 / 1 / selector / layout / storage")
    p_deploy.add_argument("--board")
    p_deploy.add_argument("--port")
    p_deploy.add_argument("--dry-run", action="store_true", help="只打印计划与命令")

    p_boot = sub.add_parser("setboot", help="改 otadata，指定下次从哪个槽启动")
    p_boot.add_argument("slot", help="0 / 1 / selector（selector = 清空 otadata 回落到 factory）")
    p_boot.add_argument("--board")
    p_boot.add_argument("--port")
    p_boot.add_argument("--dry-run", action="store_true")

    p_pack = sub.add_parser("pack", help="打包镜像库（可选烧录）")
    p_pack.add_argument("--board")
    p_pack.add_argument("--source", help="素材目录，默认 assets/")
    p_pack.add_argument("--out", help="输出路径，默认 build/storage-<board>.bin")
    p_pack.add_argument("--flash", action="store_true", help="打包后写入 storage 分区")
    p_pack.add_argument("--port")
    p_pack.add_argument("--dry-run", action="store_true")

    p_verify = sub.add_parser("verify", help="回读 otadata 与各槽 app 描述")
    p_verify.add_argument("--board")
    p_verify.add_argument("--port")

    sub.add_parser("doctor", help="环境自检")

    args = parser.parse_args(argv)

    def envelope(ok, code, data=None, errors=None, warnings=None):
        return {
            "ok": ok,
            "code": code,
            "command": args.command,
            "data": data,
            "errors": errors or [],
            "warnings": warnings or [],
        }

    try:
        root = find_root(args.root)
        boards = {b["id"]: b for b in list_boards(root)}

        if args.command == "boards":
            data = [{
                "id": b["id"],
                "name": b["display_name"],
                "chip": b["chip"],
                "flash_mb": b["flash_mb"],
                "psram_mb": b["psram_mb"],
                "display": (b.get("display") or {}).get("resolution"),
                "capabilities": b.get("capabilities", []),
            } for b in boards.values()]
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                print_table([[d["id"], d["name"], d["chip"],
                              "%dMB flash / %dMB psram" % (d["flash_mb"], d["psram_mb"]),
                              "%dx%d" % tuple(d["display"]) if d["display"] else "-",
                              ",".join(d["capabilities"])] for d in data],
                            ["id", "board", "chip", "mem", "display", "capabilities"])
            return 0

        if args.command == "new":
            app_id = args.app
            if not ID_RE.match(app_id):
                raise Fail(E_USAGE, "id 必须小写字母开头、只含小写字母/数字/连字符、≤16 字符：" + app_id)
            if not VERSION_RE.match(args.version):
                raise Fail(E_USAGE, "版本必须是 x.y.z：" + args.version)
            board = load_board(root, args.board)
            src = os.path.join(root, "examples", "hello-app")
            dst = os.path.join(root, "apps", app_id)
            if os.path.exists(dst) and not args.force:
                raise Fail(E_USAGE, "apps/%s 已存在（--force 覆盖）" % app_id)
            if not os.path.isdir(src):
                raise Fail(E_USAGE, "模板不存在：examples/hello-app")

            ignore = shutil.ignore_patterns("build", "managed_components", "sdkconfig",
                                            "sdkconfig.old", "dependencies.lock")
            if os.path.exists(dst):
                shutil.rmtree(dst)
            shutil.copytree(src, dst, ignore=ignore)

            # app.json：id / 名字 / 版本 / 工程名全部对齐
            manifest = read_json(os.path.join(dst, "app.json"))
            manifest.update({
                "id": app_id,
                "name": args.name or app_id,
                "version": args.version,
                "project": app_id,
                "board": board["id"],
                "status": "experimental",
            })
            write_json(os.path.join(dst, "app.json"), manifest)

            # CMakeLists：project(<模板名> VERSION <模板版本>) -> 新 id/版本
            cmake_path = os.path.join(dst, "CMakeLists.txt")
            cmake = open(cmake_path, "r", encoding="utf-8").read()
            cmake = re.sub(r"project\s*\(\s*hello[^)]*\)",
                           "project(%s VERSION %s)" % (app_id, args.version), cmake)
            open(cmake_path, "w", encoding="utf-8", newline="\n").write(cmake)

            # main.c：日志 TAG 换成新 id
            main_c = os.path.join(dst, "main", "main.c")
            text = open(main_c, "r", encoding="utf-8").read()
            text = text.replace('TAG = "hello"', 'TAG = "%s"' % app_id)
            open(main_c, "w", encoding="utf-8", newline="\n").write(text)

            # 分区表副本
            shutil.copy2(os.path.join(root, "partitions", "fleet.csv"),
                         os.path.join(dst, "partitions.csv"))

            data = {"id": app_id, "dir": os.path.relpath(dst, root).replace("\\", "/"),
                    "board": board["id"], "version": args.version}
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                print("已创建 %s（板卡 %s，版本 %s）" % (data["dir"], board["id"], args.version))
                print("下一步：")
                print("  python tools\\aictl.py check %s" % app_id)
                print("  python tools\\aictl.py build %s" % app_id)
            return 0

        if args.command == "apps":
            apps = list_apps(root)
            rows = []
            for a in apps:
                if args.board:
                    board = load_board(root, args.board)
                    missing = [r for r in a.get("requires", []) if r not in set(board.get("capabilities", []))]
                    fit = "OK" if not missing else "缺:" + ",".join(missing)
                else:
                    fit = ""
                rows.append([a.get("id"), a.get("version"), a.get("status", ""),
                             ",".join(a.get("requires", [])), fit, a.get("summary", "")])
            if args.json:
                print(json.dumps(envelope(True, "OK", [{
                    "id": a.get("id"), "version": a.get("version"),
                    "status": a.get("status"), "requires": a.get("requires", []),
                    "summary": a.get("summary", ""),
                } for a in apps]), ensure_ascii=False, indent=2))
            else:
                print_table(rows, ["id", "version", "status", "requires", "board ok", "summary"])
            return 0

        if args.command == "matrix":
            apps = list_apps(root)
            target = [boards[args.board]] if args.board else list(boards.values())
            rows = []
            for b in target:
                caps = set(b.get("capabilities", []))
                for a in apps:
                    missing = [r for r in a.get("requires", []) if r not in caps]
                    rows.append([b["id"], a.get("id"), a.get("version"),
                                 "yes" if not missing else "no", ",".join(missing) or "-"])
            if args.json:
                print(json.dumps(envelope(True, "OK", [{
                    "board": r[0], "app": r[1], "version": r[2],
                    "compatible": r[3] == "yes", "missing": [] if r[4] == "-" else r[4].split(","),
                } for r in rows]), ensure_ascii=False, indent=2))
            else:
                print_table(rows, ["board", "app", "version", "compatible", "missing"])
            return 0

        if args.command == "check":
            result = run_check(root, args.app or None)
            if args.json:
                print(json.dumps(envelope(result["ok"], "OK" if result["ok"] else E_CONTRACT,
                                          result, result["errors"], result["warnings"]),
                                 ensure_ascii=False, indent=2))
            else:
                for r in result["apps"]:
                    mark = "OK  " if r["ok"] else "FAIL"
                    print("%s %s" % (mark, r["id"]))
                    for e in r["errors"]:
                        print("     error  %-18s %s" % (e.get("path", ""), e["msg"]))
                    for w in r["warnings"]:
                        print("     warn   %-18s %s" % (w.get("path", ""), w["msg"]))
                for e in result["errors"]:
                    if e.get("path") == "apps":
                        print("error  " + e["msg"])
                # 全局 warning（字体/分区表等）不在任何 app 的清单里，单独打一次
                app_warn_ids = {id(x) for r in result["apps"] for x in r["warnings"]}
                for w in result["warnings"]:
                    if id(w) not in app_warn_ids:
                        print("warn   %-18s %s" % (w.get("path", ""), w["msg"]))
                print("\n%d app，%d error，%d warning" % (len(result["apps"]),
                                                          len(result["errors"]),
                                                          len(result["warnings"])))
            return 0 if result["ok"] else 1

        if args.command == "build":
            targets = list_apps(root) if args.app == "all" else [load_app(root, args.app)]
            # 构建前先过契约，避免把不合规的 app 打出来
            result = run_check(root, [a["id"] for a in targets])
            if not result["ok"]:
                raise Fail(E_CONTRACT, "契约校验未通过，先跑 aictl check 看详情",
                           errors=result["errors"])
            built = []
            for app in targets:
                board_id = args.board or app.get("board")
                load_board(root, board_id)
                print("\n=== build %s (%s) ===" % (app["id"], board_id))
                built.append(do_build(root, app, board_id, verbose=True))
            if args.json:
                print(json.dumps(envelope(True, "OK", built), ensure_ascii=False, indent=2))
            else:
                print()
                print_table([[b["id"], b["version"], human_size(b["size"]), b["sha256"], b["artifact"]]
                             for b in built], ["app", "version", "size", "sha256", "artifact"])
            return 0

        if args.command == "deploy":
            if args.slot == "storage":
                raise Fail(E_USAGE, "写镜像库用 aictl pack --flash")
            board = load_board(root, args.board) if args.board else None
            bin_path = args.bin
            if not bin_path:
                if not args.app:
                    raise Fail(E_USAGE, "需要 app id 或 --bin")
                app = load_app(root, args.app)
                board = board or load_board(root, app["board"])
                bin_path = os.path.join(root, "build", board["id"], "%s.bin" % app["id"])
                if not os.path.isfile(bin_path):
                    raise Fail(E_FLASH, "还没构建：%s（先跑 aictl build %s）"
                               % (os.path.relpath(bin_path, root), app["id"]))
            elif board is None:
                apps = [a for a in list_apps(root)]
                board = load_board(root, apps[0]["board"] if apps else "esp32s3-amoled175")
            port = resolve_port(board, args.port)
            data = do_deploy(root, board, bin_path, args.slot, port, dry_run=args.dry_run)
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                if data.get("dry_run"):
                    print("plan :", json.dumps(data["writes"], ensure_ascii=False))
                    print("port :", data["port"] or "(未指定)")
                    print("cmd  :", " ".join(data["cmd"]))
                else:
                    for w in data["writes"]:
                        print("写入 %s -> %s (%s)" % (w["file"], w["offset"], human_size(w["size"])))
                    print("完成")
            return 0

        if args.command == "setboot":
            board = load_board(root, args.board) if args.board else next(iter(boards.values()))
            port = resolve_port(board, args.port)
            data = do_setboot(root, board, args.slot, port, dry_run=args.dry_run)
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                w = data["writes"][0]
                if data.get("dry_run"):
                    print("plan : otadata seq=%d -> 下次启动 %s（%s）" % (w["seq"], w["boot_slot"], w["offset"]))
                    print("cmd  :", " ".join(data["cmd"]))
                else:
                    print("otadata seq=%d -> 下次启动 %s" % (w["seq"], w["boot_slot"]))
            return 0

        if args.command == "pack":
            board = load_board(root, args.board) if args.board else next(iter(boards.values()))
            out = args.out or os.path.join(root, "build", "storage-%s.bin" % board["id"])
            data = do_pack(root, board, args.source, out, args.flash,
                           resolve_port(board, args.port), dry_run=args.dry_run)
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                print("镜像库 %s (%s)，%d 个 app，%d 张表情"
                      % (data.get("out"), human_size(data.get("size", 0)),
                         len(data.get("apps", [])), data.get("faces", 0)))
                for a in data.get("apps", []):
                    print("  %-12s %-8s %s" % (a["id"], a["version"], human_size(a["size"])))
                if "flash" in data:
                    print("已写入 storage：%s" % data["flash"])
            return 0

        if args.command == "verify":
            board = load_board(root, args.board) if args.board else next(iter(boards.values()))
            port = resolve_port(board, args.port)
            if not port:
                raise Fail(E_FLASH, "需要 --port")
            data = do_verify(root, board, port)
            if args.json:
                print(json.dumps(envelope(True, "OK", data), ensure_ascii=False, indent=2))
            else:
                ota = data["otadata"]
                print("otadata entries: %s -> 启动槽 %s" % (ota["entries"], ota.get("boot_slot")))
                for name, desc in data["slots"].items():
                    if desc:
                        print("  %-8s %s 版本 %s  编译于 %s %s  (idf %s, elf %s)"
                              % (name, desc["project"], desc["version"], desc["date"],
                                 desc["time"], desc["idf"], desc["elf"][:16]))
                    else:
                        print("  %-8s 空 / 无有效 app 描述" % name)
            return 0

        if args.command == "doctor":
            data = do_doctor(root)
            if args.json:
                print(json.dumps(envelope(data["ok"], "OK" if data["ok"] else E_HEALTH, data),
                                 ensure_ascii=False, indent=2))
            else:
                for c in data["checks"]:
                    print("%s %-16s %s" % ("OK  " if c["ok"] else "FAIL", c["name"], c["detail"]))
                    if not c["ok"] and c["hint"]:
                        print("     -> " + c["hint"])
            return 0 if data["ok"] else 1

        raise Fail(E_USAGE, "未知命令")

    except Fail as exc:
        if args.json:
            print(json.dumps(envelope(False, exc.code, exc.data,
                                      [{"msg": exc.message}]), ensure_ascii=False, indent=2))
        else:
            sys.stderr.write("[%s] %s\n" % (exc.code, exc.message))
            if exc.data.get("tail"):
                sys.stderr.write(str(exc.data["tail"]) + "\n")
        return 1
    except json.JSONDecodeError as exc:
        msg = "JSON 解析失败：%s（第 %d 行）" % (exc.msg, exc.lineno)
        if args.json:
            print(json.dumps(envelope(False, E_CONTRACT, None,
                                      [{"msg": msg}]), ensure_ascii=False, indent=2))
        else:
            sys.stderr.write("[%s] %s\n" % (E_CONTRACT, msg))
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
