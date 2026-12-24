#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT
"""release.py - 把当前构建产物收成一个可以上传的 GitHub Release。

分两步，故意不合并：

    python tools/release.py stage  --version 1.0.0     # 收集到 dist/v1.0.0/
    python tools/release.py upload --version 1.0.0     # 建 release 并上传资产

stage 只读 build/ 与 apps/*/build/，不会重新编译；缺产物就报错让你先 build。
upload 需要 GitHub token：优先 --token，其次环境变量 GITHUB_TOKEN，最后回落到
`git credential fill`（Windows 上 GCM 存的凭据通常就带 repo 权限）。

规则见 docs/release.md。
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import aictl  # noqa: E402  复用镜像头解析，避免两处各写一份偏移

DIST = os.path.join(ROOT, "dist")

#: 整片镜像里两个固定落位的段：bootloader 在 0x0，分区表在 0x8000。
#: 其余段（factory / storage）从 partitions/fleet.csv 读，避免和第二份事实来源。
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000

#: 单文件直刷的可用性 + 素材依赖。新增 app 记得在这里补一行，
#: 否则 stage 会报错（宁可报错也不要静默漏掉一个 app）。
STANDALONE = {
    #  id       可直刷?   联网依赖          缺 storage 的退化
    "dash":    ("yes", "—", "—"),
    "gmeter":  ("yes", "—", "—"),
    "plane":   ("degraded", "—", "中文标签"),
    "watch":   ("degraded", "可选（SNTP 校时）", "中文文案"),
    "game":    ("degraded", "可选（DLNA 投屏）", "中文文案 + 音乐"),
    "xiaozhi": ("no", "必须（WiFi 凭证）", "中文 + 表情"),
    "kodictl": ("no", "必须（WiFi 凭证 + 局域网 Kodi）", "中文 + 图标"),
}

LABEL = {"yes": "✅ 刷完即用", "degraded": "⚠ 可用但退化", "no": "❌ 不可用"}


class Fail(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def app_desc(path):
    with open(path, "rb") as fp:
        return aictl.parse_app_desc(fp.read(1 << 20))


def load_apps():
    apps = []
    base = os.path.join(ROOT, "apps")
    for name in sorted(os.listdir(base)):
        p = os.path.join(base, name, "app.json")
        if not os.path.isfile(p):
            continue
        with open(p, encoding="utf-8") as fp:
            d = json.load(fp)
        d["_dir"] = os.path.join(base, name)
        apps.append(d)
    if not apps:
        raise Fail("apps/ 下没有找到 app.json")
    return apps


def idf_script():
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        raise Fail("IDF_PATH 未设置：先在 ESP-IDF 终端里跑（Windows: export.ps1）")
    script = os.path.join(idf_path, "tools", "idf.py")
    if not os.path.isfile(script):
        raise Fail("找不到 idf.py：" + script)
    return script


def merge_bin(project_dir, app_bin):
    """确保 merged-binary.bin 比 app.bin 新；返回合并镜像路径。"""
    merged = os.path.join(project_dir, "build", "merged-binary.bin")
    fresh = (os.path.isfile(merged) and os.path.isfile(app_bin)
             and os.path.getmtime(merged) >= os.path.getmtime(app_bin))
    if not fresh:
        print("[release] merge-bin: %s" % os.path.relpath(project_dir, ROOT))
        code = subprocess.call([sys.executable, idf_script(), "-C", project_dir, "merge-bin"])
        if code != 0:
            raise Fail("merge-bin 失败：" + os.path.relpath(project_dir, ROOT))
    if not os.path.isfile(merged):
        raise Fail("merge-bin 完成但没有 merged-binary.bin")
    return merged


def require_bin(path, what):
    if not os.path.isfile(path):
        raise Fail("%s 不存在：%s\n先跑 python tools/aictl.py build <%s>" %
                   (what, os.path.relpath(path, ROOT), what))
    return path


def git(*args):
    return subprocess.check_output(["git"] + list(args), cwd=ROOT).decode("utf-8").strip()


def build_full_image(dest, version, selector_merged, storage):
    """把 selector 合并镜像和镜像库拼成一整片 flash 镜像（0x0 起）。

    不重新编译：两段本来就在各自的最终地址上，这里只是按地址落位，未用区域填
    0xFF。所以刷 0x0 一条命令就能同时得到 selector 和全部 app，代价是连 NVS 一起
    覆盖（WiFi 凭证要重新配）。NVS 区必须是空白，否则说明镜像里夹了设备私有数据。
    """
    parts = aictl.load_partitions(ROOT)
    factory = parts["factory"]
    storage_off = parts["storage"]["offset"]
    total = storage_off + parts["storage"]["size"]

    img = bytearray(b"\xff" * total)

    def place(offset, path, what):
        with open(path, "rb") as fp:
            data = fp.read()
        end = offset + len(data)
        if end > total:
            raise Fail("%s 超出镜像末尾：0x%X > 0x%X" % (what, end, total))
        img[offset:end] = data

    place(BOOTLOADER_OFFSET, selector_merged, "selector 合并镜像")
    place(storage_off, storage, "镜像库")

    nvs = parts["nvs"]
    dirty = sum(1 for b in img[nvs["offset"]:nvs["offset"] + nvs["size"]] if b != 0xFF)
    if dirty:
        raise Fail("整片镜像的 NVS 区有 %d 个非空字节，可能夹带了设备凭证，拒绝发布" % dirty)

    with open(dest, "wb") as fp:
        fp.write(img)

    desc = app_desc_at(dest, factory["offset"])
    if desc is None or desc["version"] != version:
        raise Fail("整片镜像的 factory 分区不是 selector %s" % version)
    return total


def stage(version, skip_merge=False, allow_dirty=False):
    dirty = git("status", "--porcelain")
    if dirty and not allow_dirty:
        raise Fail("工作区不干净，发布产物必须能和 tag 对应：\n" + dirty[:800] +
                   "\n（先提交，或加 --allow-dirty）")
    out = os.path.join(DIST, "v" + version)
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)

    apps = load_apps()
    missing = [a["id"] for a in apps if a["id"] not in STANDALONE]
    if missing:
        raise Fail("这些 app 没在 STANDALONE 表里登记（加一行再发版）：" + ", ".join(missing))

    assets = []
    rows = []

    for app in apps:
        app_id, app_ver, board = app["id"], app["version"], app["board"]
        lib_bin = require_bin(os.path.join(ROOT, "build", board, app_id + ".bin"),
                              app_id)
        desc = app_desc(lib_bin)
        if desc is None:
            raise Fail("%s.bin 不是有效的 app 镜像" % app_id)
        if desc["version"] != app_ver:
            raise Fail("%s.bin 版本 %s 与 app.json 的 %s 不一致（先 rebuild）" %
                       (app_id, desc["version"], app_ver))

        name = "app-%s-%s.bin" % (app_id, app_ver)
        shutil.copy2(lib_bin, os.path.join(out, name))
        assets.append(name)

        kind, net, loss = STANDALONE[app_id]
        stand = ""
        if kind != "no":
            src = os.path.join(app["_dir"], "build", "merged-binary.bin")
            if not skip_merge:
                src = merge_bin(app["_dir"], os.path.join(app["_dir"], "build",
                                                         "%s.bin" % app.get("project", app_id)))
            require_bin(src, app_id + " 的 merged-binary")
            mdesc = app_desc_at(src, 0x20000)
            if mdesc is None or mdesc["version"] != app_ver:
                raise Fail("%s 的 merged-binary 里 0x20000 处不是 %s %s" %
                           (app_id, app_id, app_ver))
            stand = "standalone-%s-%s.bin" % (app_id, app_ver)
            shutil.copy2(src, os.path.join(out, stand))
            assets.append(stand)

        rows.append((app_id, app_ver, os.path.getsize(lib_bin), kind, net, loss,
                     bool(stand)))

    board = apps[0]["board"]
    sel_dir = os.path.join(ROOT, "platform", "selector")
    sel_app = require_bin(os.path.join(sel_dir, "build", "selector.bin"), "selector")
    sel_desc = app_desc(sel_app)
    if sel_desc is None:
        raise Fail("selector.bin 不是有效的 app 镜像")
    if sel_desc["version"] != version:
        raise Fail("selector 版本 %s 与发版号 %s 不一致：改 platform/selector/CMakeLists.txt "
                   "的 project(selector VERSION ...)" % (sel_desc["version"], version))

    sel_merged = os.path.join(sel_dir, "build", "merged-binary.bin")
    if not skip_merge:
        sel_merged = merge_bin(sel_dir, sel_app)
    require_bin(sel_merged, "selector 的 merged-binary")
    sel_name = "fleet-%s-selector.bin" % version
    shutil.copy2(sel_merged, os.path.join(out, sel_name))
    assets.append(sel_name)

    storage = require_bin(os.path.join(ROOT, "build", "storage-%s.bin" % board),
                          "镜像库（pack）")
    want = aictl.load_partitions(ROOT)["storage"]["size"]
    got = os.path.getsize(storage)
    if got != want:
        raise Fail("镜像库大小 %d != 分区大小 %d" % (got, want))
    st_name = "fleet-%s-storage.bin" % version
    shutil.copy2(storage, os.path.join(out, st_name))
    assets.append(st_name)

    full_name = "fleet-%s-full.bin" % version
    full_total = build_full_image(os.path.join(out, full_name), version, sel_merged, storage)
    assets.append(full_name)
    print("[release] 整片镜像 %s（0x0 一条命令，含 selector + 全部 app，%s）" %
          (full_name, human(full_total)))

    sums = []
    for name in assets:
        sums.append("%s  %s" % (sha256(os.path.join(out, name)), name))
    with open(os.path.join(out, "SHA256SUMS.txt"), "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(sums) + "\n")

    head = git("rev-parse", "--short", "HEAD")
    part = sha256(os.path.join(ROOT, "partitions", "fleet.csv"))[:12]
    prev = prev_release_tag(version)
    changes = changes_since(prev) if prev else None
    app_delta = None
    if prev:
        old = app_versions_at(prev)
        app_delta = {}
        for a in apps:
            ov = old.get(a["id"])
            app_delta[a["id"]] = ("new" if ov is None else
                                  "changed" if ov != a["version"] else "same")
    with open(os.path.join(out, "notes.md"), "w", encoding="utf-8", newline="\n") as fp:
        fp.write(notes(version, head, part, rows, sel_desc, assets,
                       prev, changes, app_delta))
    print("[release] notes: %s" % (
        "增量，基线 %s（%d 条变更，变化的 app：%s）" % (
            prev, len(changes or []),
            ", ".join("%s=%s" % (k, v) for k, v in (app_delta or {}).items()
                      if v != "same") or "无")
        if prev else "首版完整说明（后续版本只写增量）"))

    print("\n[release] dist/v%s/ 就绪（%d 个资产，%s）" % (
        version, len(assets), human(sum(os.path.getsize(os.path.join(out, a)) for a in assets))))
    for name in assets:
        print("  %-46s %s" % (name, human(os.path.getsize(os.path.join(out, name)))))
    print("\n下一步：\n"
          "  git tag -a v%s -m \"esp32-fleet v%s\"\n"
          "  git push origin v%s\n"
          "  python tools/release.py upload --version %s" % (version, version, version, version))
    return out


def app_desc_at(path, offset):
    with open(path, "rb") as fp:
        fp.seek(offset)
        blob = fp.read(0x1000)
    return aictl.parse_app_desc(blob)


def human(n):
    return "%.1f MB" % (n / 1048576.0) if n >= 1048576 else "%.0f KB" % (n / 1024.0)


def prev_release_tag(version):
    """比当前版本小的最大 tag（vX.Y.Z）；没有就返回 None（= 首个版本）。"""
    tags = [t for t in git("tag", "--list", "v*").split()
            if re.match(r"^v\d+\.\d+\.\d+$", t)]
    cur = tuple(int(x) for x in version.split("."))
    older = [(tuple(int(x) for x in t[1:].split(".")), t) for t in tags]
    older = [x for x in older if x[0] < cur]
    return max(older)[1] if older else None


def changes_since(tag):
    """上一个 tag 到 HEAD 的提交标题，滤掉纯维护类（chore/docs/ci/release...）。"""
    out = git("log", "--no-merges", "--format=%s", "%s..HEAD" % tag)
    skip = ("chore", "docs", "test", "ci", "style", "build", "release")
    picked = []
    for line in out.splitlines():
        line = line.strip()
        if not line:
            continue
        m = re.match(r"^([A-Za-z]+)(?:\(([^)]*)\))?\s*:", line)
        kind = m.group(1).lower() if m else ""
        scope = (m.group(2) or "").lower() if m else ""
        if kind in skip or scope in skip:
            continue
        picked.append(line)
    return picked


def app_versions_at(ref):
    """读某个提交里各 app 声明的版本；读不到记 None。"""
    out = {}
    for app in load_apps():
        try:
            blob = subprocess.check_output(
                ["git", "show", "%s:apps/%s/app.json" % (ref, app["id"])],
                cwd=ROOT, stderr=subprocess.DEVNULL).decode("utf-8")
            out[app["id"]] = json.loads(blob).get("version")
        except (subprocess.CalledProcessError, ValueError):
            out[app["id"]] = None
    return out


def selector_version_at(ref):
    try:
        txt = git("show", "%s:platform/selector/CMakeLists.txt" % ref)
    except subprocess.CalledProcessError:
        return None
    m = re.search(r"project\(selector VERSION ([0-9.]+)\)", txt)
    return m.group(1) if m else None


def notes(version, head, part_sha, rows, sel_desc, assets,
          prev_tag=None, changes=None, app_delta=None):
    """生成 release 正文。

    首个版本写完整说明（安装方式、单文件可用性、兼容性）；之后每个版本只写增量：
    本版改了什么、哪些产物变了、兼容性，安装方式用一行链接指回首个版本。
    每个版本都重抄一遍安装命令既占篇幅，又容易和新版本的实际布局脱节。
    规则见 docs/zh/release.md。
    """
    lines = []
    add = lines.append
    if prev_tag is None:
        _notes_full(add, version, head, part_sha, rows, sel_desc, assets)
    else:
        _notes_delta(add, version, head, part_sha, prev_tag, rows, changes, app_delta)
    return "\n".join(lines) + "\n"


def _notes_full(add, version, head, part_sha, rows, sel_desc, assets):
    """首个版本：完整说明，后续版本只链接到这里。"""
    add("esp32-fleet **v%s** 的发布产物。镜像全部来自 tag 对应的提交 `%s`，"
        "由 `tools/aictl.py` 构建、`tools/release.py` 收集。" % (version, head))
    add("")
    add("## 怎么刷")
    add("")
    add("**整机一个文件（最省事）** —— 下载 `fleet-%s-full.bin`，一条命令：" % version)
    add("")
    add("```bash")
    add("esptool --chip esp32s3 -p <口> write-flash 0x0 fleet-%s-full.bin" % version)
    add("```")
    add("")
    add("刷完直接进 selector：7 个 app 已经躺在镜像库里，**按需点选安装**——点哪个才把哪个"
        "写进运行槽，不点的都不占运行空间；想换应用回 selector 再点另一个，不用重新刷机。"
        "`full` 从 `0x0` 连续写到镜像库末尾，会连 `nvs` 一起覆盖，WiFi 凭证和 IMU 标定"
        "要在 selector 里重新配一次。")
    add("")
    add("**整机两个文件（想保留 WiFi 凭证和标定）** —— 分段写，跳过 `nvs`：")
    add("")
    add("```bash")
    add("esptool --chip esp32s3 -p <口> write-flash 0x0      fleet-%s-selector.bin" % version)
    add("esptool --chip esp32s3 -p <口> write-flash 0x820000 fleet-%s-storage.bin" % version)
    add("```")
    add("")
    add("刷完自动进 selector：7 个 app 都在镜像库里，点一下装进 A/B 槽运行，"
        "长按 BOOT 随时回到选择器。`selector.bin` 里已经带了 bootloader、分区表和"
        "清零的 otadata，所以一条命令就能从任意状态（包括空片）恢复。")
    add("")
    add("**只更新某个 app** —— 不要整机刷，把它塞进镜像库：")
    add("")
    add("```bash")
    add("cp app-<id>-<ver>.bin <镜像库目录>/     # 同 id 只留一份")
    add("python tools/aictl.py pack --flash --port <口>")
    add("```")
    add("")
    add("**单文件直刷（不装 selector）** —— `standalone-*.bin` 同样是 0x0 起始的合并镜像：")
    add("")
    add("```bash")
    example = next((("standalone-%s-%s.bin" % (r[0], r[1])) for r in rows if r[6]),
                   "standalone-<id>-<ver>.bin")
    add("esptool --chip esp32s3 -p <口> write-flash 0x0 " + example)
    add("```")
    add("")
    add("注意它会覆盖 `0x20000` 上的 selector。想回到选择器，重新刷一次 "
        "`fleet-%s-selector.bin` 即可；NVS（WiFi 凭证、设置）和 storage（字体/表情）"
        "不受影响。" % version)
    add("")
    add("## 单文件能不能直接用")
    add("")
    add("| app | 版本 | 直刷后 | 联网依赖 | 缺 storage 素材时 | 单文件 |")
    add("| --- | --- | --- | --- | --- | --- |")
    for app_id, ver, _size, kind, net, loss, has_stand in rows:
        add("| %s | %s | %s | %s | %s | %s |" % (
            app_id, ver, LABEL[kind], net, loss,
            "`standalone-%s-%s.bin`" % (app_id, ver) if has_stand else "—（需先配网）"))
    add("")
    add("三条要点：")
    add("")
    add("1. **WiFi 凭证不在固件里。** 它只存在 NVS，由 selector 的 WIFI 页写入；"
        "xiaozhi 还支持编译期 `CONFIG_XZ_WIFI_SSID`。所以任何预编译的联网 app 在"
        "全新设备上都连不上网——不是烧不进去，是不知道连哪张网。xiaozhi 因此不提供单文件。")
    add("2. **字体和表情在 storage 里**（21 MB 镜像库）。没有它，中文会退化成 "
        "Montserrat 缺字、xiaozhi 用内置表情、game 没有音乐；英文界面和交互不受影响。")
    add("3. **dash / gmeter 是纯 IMU 应用**，不联网、不读 storage，单文件刷完就是完整体验。")
    add("")
    add("## 版本")
    add("")
    add("- selector `%s`（`project(selector VERSION %s)`）" % (sel_desc["version"], sel_desc["version"]))
    add("- 分区表 `partitions/fleet.csv` sha256 前 12 位：`%s`" % part_sha)
    add("- 资产 `%d` 个，校验和见 `SHA256SUMS.txt`" % len(assets))
    add("")
    add("分区表 sha 不同意味着**布局不兼容**：那个版本要用它自己的 selector，"
        "不能和这个版本的 storage 混用。")


def _notes_delta(add, version, head, part_sha, prev_tag, rows, changes, app_delta):
    """后续版本：只写增量。安装步骤指回首版。"""
    add("esp32-fleet **v%s** 增量更新（基线 `%s`，提交 `%s`）。"
        % (version, prev_tag, head))
    add("")
    add("这一版只替换有变化的产物；安装方式、分区表布局与 `%s` 相同，不在这里重复。"
        % prev_tag)
    add("")
    add("## 本版变更")
    add("")
    if changes:
        for c in changes:
            add("- " + c)
    else:
        add("- 未记录（`%s..HEAD` 没有可用的提交标题）" % prev_tag)
    add("")
    add("## 产物变化")
    add("")
    add("| 文件 | 状态 |")
    add("| --- | --- |")
    delta = app_delta or {}
    added = []
    changed = []
    for app_id, ver, _size, kind, net, loss, has_stand in rows:
        state = delta.get(app_id, "same")
        label = {"new": "**新增**", "changed": "**更新**"}.get(state, "未变")
        if state == "new":
            added.append("%s %s" % (app_id, ver))
        elif state == "changed":
            changed.append("%s %s" % (app_id, ver))
        add("| `app-%s-%s.bin` | %s |" % (app_id, ver, label))
    add("| `fleet-%s-full.bin` | 整片镜像，含上述全部内容 |" % version)
    add("| `fleet-%s-selector.bin` + `-storage.bin` | 分段写，跳过 `nvs` |" % version)
    add("")
    parts = []
    if added:
        parts.append("新增 app：**%s**" % "、".join(added))
    if changed:
        parts.append("更新的 app：**%s**" % "、".join(changed))
    if parts:
        add("；".join(parts) + "；其余 app 与 `%s` 完全相同。" % prev_tag)
    else:
        add("这一版没有 app 版本变化（只改了 selector 或打包内容）。")
    add("")
    add("## 兼容性")
    add("")
    add("- 分区表 `partitions/fleet.csv` sha256 前 12 位：`%s`" % part_sha)
    add("- selector `%s`，与 `%s` 同一张分区表：storage 可直接沿用，NVS 不受影响"
        % (version, prev_tag))
    add("- `full` 从 `0x0` 连续写会覆盖 `nvs`（WiFi 凭证、安装标定）；"
        "想保留就用 `selector` + `storage` 两条命令分段写")
    add("")
    add("完整安装步骤、单文件直刷的可用性、分区表说明见 "
        "[%s](https://github.com/%s/releases/tag/%s)。"
        % (prev_tag, repo_slug(), prev_tag))


# ---------------------------------------------------------------- 上传

def repo_slug():
    url = git("remote", "get-url", "origin")
    m = re.search(r"github\.com[:/](?P<owner>[^/]+)/(?P<repo>[^/\s]+?)(?:\.git)?$", url)
    if not m:
        raise Fail("看不懂 origin：" + url)
    return m.group("owner") + "/" + m.group("repo")


def token_from_git():
    try:
        out = subprocess.check_output(
            ["git", "credential", "fill"],
            input=b"protocol=https\nhost=github.com\n\n", cwd=ROOT)
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None
    for line in out.decode("utf-8", "replace").splitlines():
        if line.startswith("password="):
            return line[len("password="):].strip()
    return None


def api(method, path, token, payload=None, data=None, ctype="application/json",
        base="https://api.github.com", timeout=900):
    """发一个 GitHub API 请求。遇到 5xx / 网络中断重试：代理偶尔会丢 21MB 的大包。"""
    url = path if path.startswith("http") else base + path
    body = data
    if payload is not None:
        body = json.dumps(payload).encode("utf-8")

    last = None
    for attempt in range(1, 4):
        req = urllib.request.Request(url, data=body, method=method)
        req.add_header("Authorization", "Bearer " + token)
        req.add_header("Accept", "application/vnd.github+json")
        req.add_header("User-Agent", "esp32-fleet-release")
        if body is not None:
            req.add_header("Content-Type", ctype)
            req.add_header("Content-Length", str(len(body)))
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                raw = resp.read()
        except urllib.error.HTTPError as e:
            detail = e.read().decode("utf-8", "replace")[:400]
            if e.code >= 500 and attempt < 3:
                print("[release] HTTP %d，%d 秒后重试" % (e.code, attempt * 3))
                time.sleep(attempt * 3)
                last = "%s %s -> HTTP %d\n%s" % (method, url, e.code, detail)
                continue
            raise Fail("%s %s -> HTTP %d\n%s" % (method, url, e.code, detail))
        except (urllib.error.URLError, OSError) as e:
            if attempt < 3:
                print("[release] 网络错误（%s），%d 秒后重试" % (e, attempt * 3))
                time.sleep(attempt * 3)
                last = "%s %s -> %s" % (method, url, e)
                continue
            raise Fail("%s %s -> %s" % (method, url, e))
        if not raw:
            return {}
        return json.loads(raw.decode("utf-8"))
    raise Fail(last or "未知网络错误")


def upload(version, token=None, draft=False, only=None):
    out = os.path.join(DIST, "v" + version)
    notes_path = os.path.join(out, "notes.md")
    if not os.path.isfile(notes_path):
        raise Fail("先跑 stage：%s 不存在" % os.path.relpath(notes_path, ROOT))
    token = token or os.environ.get("GITHUB_TOKEN") or token_from_git()
    if not token:
        raise Fail("没有 token：设 GITHUB_TOKEN，或用 --token 传一个带 repo 权限的 PAT")

    slug = repo_slug()
    tag = "v" + version
    head = git("rev-parse", "HEAD")
    with open(notes_path, encoding="utf-8") as fp:
        body = fp.read()

    print("[release] %s @ %s" % (slug, tag))
    try:
        rel = api("POST", "/repos/%s/releases" % slug, token, {
            "tag_name": tag,
            "target_commitish": head,
            "name": "esp32-fleet " + tag,
            "body": body,
            "draft": draft,
            "prerelease": False,
        })
    except Fail as e:
        if "already_exists" not in str(e):
            raise
        rel = api("GET", "/repos/%s/releases/tags/%s" % (slug, tag), token)
        print("[release] 已存在，复用 #%s" % rel["id"])
        if rel.get("body") != body:
            print("[release] 用 notes.md 更新 release 正文")
            rel = api("PATCH", "/repos/%s/releases/%d" % (slug, rel["id"]), token,
                      {"body": body})

    existing = {a["name"]: a["id"] for a in rel.get("assets", [])}
    # notes.md 是 release 正文，不当资产传；其余可下载文件全部同步。
    names = sorted(n for n in os.listdir(out)
                   if n.endswith(".bin") or n == "SHA256SUMS.txt")
    if only:
        unknown = sorted(set(only) - set(names))
        if unknown:
            raise Fail("dist/v%s 里没有这些资产：%s" % (version, ", ".join(unknown)))
        names = [n for n in names if n in only]
    for name in names:
        path = os.path.join(out, name)
        size = os.path.getsize(path)
        if name in existing:
            print("[release] 覆盖同名资产 %s" % name)
            api("DELETE", "/repos/%s/releases/assets/%d" % (slug, existing[name]), token)
        print("[release] 上传 %-42s %s" % (name, human(size)))
        with open(path, "rb") as fp:
            data = fp.read()
        api("POST", rel["upload_url"].split("{")[0] + "?name=" + name, token,
            data=data, ctype="application/octet-stream")
    print("[release] 完成：%s" % rel["html_url"])
    return rel["html_url"]


def main(argv):
    ap = argparse.ArgumentParser(prog="release.py", description="打包 / 上传 GitHub Release")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("stage", help="收集 dist/v<ver>/（不编译）")
    p.add_argument("--version", required=True)
    p.add_argument("--skip-merge", action="store_true", help="不跑 merge-bin，用现有文件")
    p.add_argument("--allow-dirty", action="store_true", help="允许工作区有未提交改动")

    p = sub.add_parser("upload", help="建 release 并上传资产")
    p.add_argument("--version", required=True)
    p.add_argument("--token")
    p.add_argument("--draft", action="store_true")
    p.add_argument("--only", action="append", metavar="NAME",
                   help="只传指定资产，可重复（默认传 dist 里全部 .bin）")

    args = ap.parse_args(argv)
    try:
        if args.cmd == "stage":
            stage(args.version, args.skip_merge, args.allow_dirty)
        else:
            upload(args.version, args.token, args.draft, args.only)
    except Fail as e:
        print("[E_RELEASE] %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
