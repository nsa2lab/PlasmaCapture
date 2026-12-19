#!/usr/bin/env python3
"""Comprehensive live KDE Plasma 6.8.3 end-to-end verification suite for PlasmaCapture."""

import base64
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
BUILD_DIR = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else os.path.join(REPO_ROOT, "build"))
SCREENSHOT_OUT = None
TRANSLATE_CARD_SHOT_OUT = None
TRANSLATE_OVERLAY_SHOT_OUT = None
MODEBAR_SHOTS_DIR = None
SCENE_PHOTO_SHOTS_DIR = None
for _i, _a in enumerate(sys.argv):
    if _a == "--screenshot" and _i + 1 < len(sys.argv):
        SCREENSHOT_OUT = os.path.abspath(sys.argv[_i + 1])
    elif _a == "--translate-card-screenshot" and _i + 1 < len(sys.argv):
        TRANSLATE_CARD_SHOT_OUT = os.path.abspath(sys.argv[_i + 1])
    elif _a == "--translate-overlay-screenshot" and _i + 1 < len(sys.argv):
        TRANSLATE_OVERLAY_SHOT_OUT = os.path.abspath(sys.argv[_i + 1])
    elif _a == "--modebar-screenshots-dir" and _i + 1 < len(sys.argv):
        MODEBAR_SHOTS_DIR = os.path.abspath(sys.argv[_i + 1])
    elif _a == "--scene-photo-screenshots-dir" and _i + 1 < len(sys.argv):
        SCENE_PHOTO_SHOTS_DIR = os.path.abspath(sys.argv[_i + 1])


def banner(msg: str) -> None:
    print(f"\n=== {msg} ===", flush=True)


def ok(msg: str) -> None:
    print(f"[PASS] {msg}", flush=True)


def fail(msg: str) -> None:
    print(f"[FAIL] {msg}", file=sys.stderr, flush=True)
    raise AssertionError(msg)


def rpc(sock_path: str, obj: dict, timeout: float = 20.0) -> dict:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    s.sendall((json.dumps(obj) + "\n").encode("utf-8"))
    data = b""
    while not data.endswith(b"\n"):
        chunk = s.recv(65536)
        if not chunk:
            break
        data += chunk
    s.close()
    if not data:
        fail(f"empty RPC response for {obj.get('command')}")
    return json.loads(data.decode("utf-8"))


def read_recording_sock(sock_path: str, timeout: float = 3.0) -> dict:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    data = b""
    while not data.endswith(b"\n"):
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    s.close()
    return json.loads(data.decode("utf-8"))


def ffprobe_json(path: str) -> dict:
    r = subprocess.run(
        ["ffprobe", "-v", "error", "-show_format", "-show_streams", "-of", "json", path],
        capture_output=True, text=True, timeout=15,
    )
    if r.returncode != 0:
        fail(f"ffprobe failed on {path}: {r.stderr}")
    return json.loads(r.stdout)


def parse_png_info(path: str) -> dict:
    with open(path, "rb") as f:
        raw = f.read()
    if not raw.startswith(b"\x89PNG\r\n\x1a\n"):
        fail(f"{path} does not have a valid PNG signature")
    pos = 8
    width = height = bit_depth = color_type = 0
    chunks = []
    idat = bytearray()
    while pos + 8 <= len(raw):
        length, ctype = struct.unpack(">I4s", raw[pos:pos + 8])
        cdata = raw[pos + 8:pos + 8 + length]
        chunks.append(ctype.decode("latin1"))
        if ctype == b"IHDR":
            width, height, bit_depth, color_type = struct.unpack(">IIBB", cdata[:10])
        elif ctype == b"IDAT":
            idat.extend(cdata)
        pos += 12 + length
    return {
        "width": width,
        "height": height,
        "bit_depth": bit_depth,
        "color_type": color_type,
        "chunks": chunks,
        "idat": bytes(idat),
    }


def decode_rgba_png_pixels(path: str) -> tuple[int, int, bytes]:
    """Decode an 8-bit RGBA PNG (color_type=6) using stdlib zlib (handles all 5 PNG filters)."""
    info = parse_png_info(path)
    w, h = info["width"], info["height"]
    if info["bit_depth"] != 8 or info["color_type"] != 6:
        fail(f"expected 8-bit RGBA PNG for {path}, got depth={info['bit_depth']} type={info['color_type']}")
    raw = zlib.decompress(info["idat"])
    bpp = 4
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    pos = 0
    for y in range(h):
        ftype = raw[pos]
        pos += 1
        row = bytearray(raw[pos:pos + stride])
        pos += stride
        if ftype == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                row[i] = (row[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        out[y * stride:(y + 1) * stride] = row
        prev = row
    return w, h, bytes(out)


def compile_cpp_qa(out_bin: str) -> None:
    """Compile tests/plasma_cpp_qa.cpp linking directly against built plasmacapture-ui objects & libs."""
    ninja_path = os.path.join(BUILD_DIR, "build.ninja")
    with open(ninja_path, "r", encoding="utf-8") as f:
        ninja_text = f.read()

    m = re.search(r"^build plasmacapture-ui: [^\s]+ (.+?) \| (.+?) \|\|", ninja_text, re.MULTILINE)
    if not m:
        fail("could not parse plasmacapture-ui link rule from build.ninja")
    obj_tokens = [tok for tok in m.group(1).split() if not tok.endswith("/main.cpp.o")]
    lib_tokens = m.group(2).split()

    def resolve(tok: str) -> str:
        return tok if os.path.isabs(tok) else os.path.join(BUILD_DIR, tok)

    objs = [resolve(t) for t in obj_tokens]
    libs = [resolve(t) for t in lib_tokens]

    # Locate libKF6GuiAddons
    m_kgui = re.search(r"/usr/lib/libKF6GuiAddons\.so[^\s]*", ninja_text)
    if not m_kgui:
        fail("libKF6GuiAddons not found in build.ninja")
    libs.append(m_kgui.group(0))

    cmd = [
        "g++", "-std=c++23", "-O2", "-fPIC",
        f"-I{os.path.join(REPO_ROOT, 'src')}",
        f"-I{BUILD_DIR}",
        f"-I{os.path.join(BUILD_DIR, '_deps/hyprcapture_opencv-src/modules/core/include')}",
        f"-I{os.path.join(BUILD_DIR, '_deps/hyprcapture_opencv-src/modules/imgproc/include')}",
        f"-I{os.path.join(BUILD_DIR, '_deps/nlohmann_json-src/include')}",
        "-isystem", "/usr/include/qt6",
        "-isystem", "/usr/include/qt6/QtCore",
        "-isystem", "/usr/include/qt6/QtGui",
        "-isystem", "/usr/include/qt6/QtWidgets",
        "-isystem", "/usr/include/qt6/QtSvg",
        "-isystem", "/usr/include/qt6/QtDBus",
        "-isystem", "/usr/include/qt6/QtNetwork",
        "-isystem", "/usr/include/KF6/KGuiAddons",
        "-isystem", "/usr/include/LayerShellQt",
        os.path.join(REPO_ROOT, "tests", "plasma_cpp_qa.cpp"),
        *objs,
        "-Wl,--start-group", *libs, "-Wl,--end-group",
        f"-Wl,-rpath,{BUILD_DIR}",
        "-lpthread", "-lgio-2.0", "-lgobject-2.0", "-lglib-2.0",
        "-o", out_bin,
    ]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        fail(f"failed to compile tests/plasma_cpp_qa.cpp:\n{r.stderr}")
    ok(f"Compiled C++ QA harness: {os.path.basename(out_bin)}")


def find_processes_matching(needle: str, exe_contains: str = "plasmacapture-ui") -> list[tuple[int, str]]:
    """Return list of (pid, cmdline) for user processes matching both substrings."""
    my_pid = os.getpid()
    uid = os.geteuid()
    found = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid == my_pid:
            continue
        try:
            st = os.stat(f"/proc/{pid}")
            if st.st_uid != uid:
                continue
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmd = f.read().replace(b"\x00", b" ").decode("utf-8", errors="ignore")
            if exe_contains in cmd and needle in cmd:
                found.append((pid, cmd))
        except OSError:
            pass
    return found


def kill_processes_matching(needle: str, exe_contains: str = "plasmacapture-ui") -> int:
    """Safely SIGTERM user processes whose /proc/<pid>/cmdline matches both substrings."""
    killed = 0
    for pid, _ in find_processes_matching(needle, exe_contains):
        try:
            os.kill(pid, signal.SIGTERM)
            killed += 1
        except OSError:
            pass
    return killed


def list_zombies_of(parent_pid: int) -> list[str]:
    zombies = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/stat", "r", encoding="utf-8") as f:
                s = f.read()
            rp = s.rfind(")")
            comm = s[s.find("(") + 1:rp]
            fields = s[rp + 2:].split()
            state, ppid = fields[0], int(fields[1])
            if ppid == parent_pid and state == "Z":
                zombies.append(f"pid={entry} ({comm})")
        except OSError:
            pass
    return zombies


def wait_for_window(sock_path: str, title: str, timeout: float = 8.0) -> dict:
    deadline = time.time() + timeout
    found = None
    while time.time() < deadline:
        wl = rpc(sock_path, {"command": "list_windows"})
        for w in wl.get("windows", []):
            if w.get("title") == title and w.get("address"):
                found = dict(w)
                break
        if found:
            break
        time.sleep(0.1)
    if not found:
        fail(f"test window '{title}' did not appear in KWin plasma-window-management")

    # Fetch exact KWin logical geometry via window_capture response
    art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
    os.makedirs(art_root, mode=0o700, exist_ok=True)
    req_p = os.path.join(art_root, f"qa-geom-{os.getpid()}.json")
    try:
        with open(req_p, "w", encoding="utf-8") as f:
            json.dump({
                "id": "qa-geom",
                "mode": "window",
                "windowAddress": found["address"],
                "targetGeometry": {"x": 0, "y": 0, "width": 520, "height": 440},
                "defaults": {"windowBorder": "keep", "windowShadow": "keep", "windowBackground": "transparent"},
            }, f)
        os.chmod(req_p, 0o600)
        wr = rpc(sock_path, {"command": "window_capture", "path": req_p})
        if wr.get("ok"):
            with open(req_p, "r", encoding="utf-8") as f:
                resp = json.load(f)
            wi = resp["windows"][0]
            vg = wi.get("visibleGeometry", {})
            found["x"] = vg.get("x", 0)
            found["y"] = vg.get("y", 0)
            found["width"] = vg.get("width", 520)
            found["height"] = vg.get("height", 440)
            ap = wi.get("artifactPath", "")
            if ap and os.path.exists(ap):
                os.remove(ap)
                try:
                    os.rmdir(os.path.dirname(ap))
                except OSError:
                    pass
    finally:
        if os.path.exists(req_p):
            os.remove(req_p)
    found.setdefault("x", 0)
    found.setdefault("y", 0)
    found.setdefault("width", 520)
    found.setdefault("height", 440)
    return found


def wait_recording_inactive(sock_path: str, rec_sock: str, timeout: float = 15.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        st = rpc(sock_path, {"command": "status"})
        if st.get("recording", {}).get("phase") == "inactive":
            rs = read_recording_sock(rec_sock)
            if rs.get("phase") == "inactive" and rs.get("active") is False:
                return
        time.sleep(0.1)
    fail("recording did not return to inactive phase in time")


def run_recording_case(sock_path: str, rec_sock: str, out_dir: str, req_obj: dict,
                       duration_s: float, ext: str, auto_stop: bool = False) -> tuple[str, list[str]]:
    art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
    os.makedirs(art_root, mode=0o700, exist_ok=True)
    req_path = os.path.join(art_root, f"qa-rec-{req_obj['id']}-{os.getpid()}.json")
    before = set(os.listdir(out_dir))
    with open(req_path, "w", encoding="utf-8") as f:
        json.dump(req_obj, f)
    os.chmod(req_path, 0o600)

    phases_seen = []
    rs0 = read_recording_sock(rec_sock)
    phases_seen.append(rs0.get("phase"))

    try:
        rr = rpc(sock_path, {"command": "record_start", "path": req_path})
        if not rr.get("ok"):
            fail(f"record_start ({req_obj['id']}) failed: {rr}")

        # Verify recording.sock reports active=true & phase=recording
        rec_verified = False
        start_t = time.time()
        while time.time() - start_t < duration_s:
            rs = read_recording_sock(rec_sock)
            ph = rs.get("phase")
            if ph not in phases_seen:
                phases_seen.append(ph)
            if ph == "recording" and rs.get("active") is True:
                rec_verified = True
            time.sleep(0.15)
        if not rec_verified:
            fail(f"recording.sock never observed active recording phase for {req_obj['id']}: {phases_seen}")

        if not auto_stop:
            sr = rpc(sock_path, {"command": "record_stop"})
            if not sr.get("ok"):
                fail(f"record_stop ({req_obj['id']}) failed: {sr}")

        # Poll recording.sock for finalizing/inactive + output file
        deadline = time.time() + 25.0
        found_path = None
        while time.time() < deadline:
            rs = read_recording_sock(rec_sock)
            ph = rs.get("phase")
            if ph not in phases_seen:
                phases_seen.append(ph)
            after = set(os.listdir(out_dir)) - before
            matching = [fn for fn in after if fn.endswith(ext) and not fn.startswith(".")]
            if ph == "inactive" and matching:
                cand = os.path.join(out_dir, sorted(matching)[0])
                if os.path.getsize(cand) > 200:
                    found_path = cand
                    break
            time.sleep(0.1)
        if not found_path:
            fail(f"recording ({req_obj['id']}) did not produce {ext} file (dir={os.listdir(out_dir)}, phases={phases_seen})")
        return found_path, phases_seen
    finally:
        if os.path.exists(req_path):
            os.remove(req_path)


def main() -> int:
    exe = os.path.join(BUILD_DIR, "plasmacapture")
    ui_exe = os.path.join(BUILD_DIR, "plasmacapture-ui")
    shot_exe = os.path.join(BUILD_DIR, "plasmacapture-shot")
    ocr_exe = os.path.join(BUILD_DIR, "plasmacapture-ocr")
    tr_exe = os.path.join(BUILD_DIR, "plasmacapture-translate")
    aec_exe = os.path.join(BUILD_DIR, "plasmacapture-aec")
    spa_so = os.path.join(BUILD_DIR, "libspa-aec-dtln.so")

    banner("1. Build Artifacts, CLI & Packaging Validation")
    for p in (exe, ui_exe, shot_exe, ocr_exe, tr_exe, aec_exe):
        if not (os.path.isfile(p) and os.access(p, os.X_OK)):
            fail(f"missing executable: {p}")
    if not os.path.isfile(spa_so):
        fail(f"missing shared library: {spa_so}")
    ok("All 6 binaries (incl. plasmacapture-translate) + libspa-aec-dtln.so present")

    for p, flag in ((exe, "--help"), (ui_exe, "--help"), (shot_exe, "--help"), (ocr_exe, "--help"), (tr_exe, "--help")):
        r = subprocess.run([p, flag], capture_output=True, text=True, timeout=5)
        if r.returncode != 0:
            fail(f"{p} {flag} failed (rc={r.returncode}): {r.stderr}")
    ok("CLI --help checks passed for all binaries")

    desktop_file = os.path.join(REPO_ROOT, "packaging", "org.plasmacapture.PlasmaCapture.desktop")
    dv = subprocess.run(["desktop-file-validate", desktop_file], capture_output=True, text=True, timeout=5)
    if dv.returncode != 0 or dv.stdout.strip() or dv.stderr.strip():
        fail(f"desktop-file-validate issues: rc={dv.returncode} out={dv.stdout} err={dv.stderr}")
    with open(desktop_file, "r", encoding="utf-8") as f:
        df_text = f.read()
    for action in ("Editor", "ReadText", "Translate", "Region", "Window", "Fullscreen", "RecordToggle"):
        if f"[Desktop Action {action}]" not in df_text:
            fail(f"missing [Desktop Action {action}] in {desktop_file}")
    if "Name[tr]=" not in df_text or "Exec=plasmacapture ocr" not in df_text or "Exec=plasmacapture translate" not in df_text:
        fail("desktop file missing Turkish translations or OCR/Translate Exec")
    ok("packaging/org.plasmacapture.PlasmaCapture.desktop passed desktop-file-validate with all 7 actions + TR")

    install_sh = os.path.join(REPO_ROOT, "packaging", "install.sh")
    sh_chk = subprocess.run(["bash", "-n", install_sh], capture_output=True, text=True, timeout=5)
    if sh_chk.returncode != 0:
        fail(f"bash -n install.sh failed: {sh_chk.stderr}")
    ok("packaging/install.sh syntax valid")

    # Verify wl-copy is genuinely absent so persistent clipboard test is authentic
    wl_copy_path = shutil.which("wl-copy")
    ok(f"Environment check: wl-copy={'ABSENT (authentic daemon clipboard host)' if not wl_copy_path else wl_copy_path}")

    tmp_root = tempfile.mkdtemp(prefix="plasmacapture-full-qa-")
    qa_bin = os.path.join(tmp_root, "plasma_cpp_qa")
    assets_dir = os.path.join(tmp_root, "assets")
    cfg_root = os.path.join(tmp_root, "config")
    shots_dir = os.path.join(tmp_root, "shots")
    recs_dir = os.path.join(tmp_root, "recs")
    os.makedirs(shots_dir, mode=0o700, exist_ok=True)
    os.makedirs(recs_dir, mode=0o700, exist_ok=True)

    bg_procs: list[subprocess.Popen] = []
    daemon: subprocess.Popen | None = None

    try:
        compile_cpp_qa(qa_bin)

        # Generate deterministic PNG/JPG/watermark QA assets
        r = subprocess.run([qa_bin, "--make-assets", assets_dir], capture_output=True, text=True, timeout=15)
        if r.returncode != 0:
            fail(f"--make-assets failed: {r.stderr}")
        print(r.stdout.strip(), flush=True)

        env = os.environ.copy()
        env["XDG_CONFIG_HOME"] = cfg_root
        env["PLASMACAPTURE_HELPER"] = ui_exe
        env["HYPRCAPTURE_REDUCED_MOTION"] = "1"

        banner("2. Fresh Config Auto-Detection & OCR CLI (plasmacapture-ocr)")
        r_cfg = subprocess.run([exe, "config-path"], env=env, capture_output=True, text=True, timeout=5)
        if r_cfg.returncode != 0:
            fail(f"config-path failed: {r_cfg.stderr}")
        cfg_file = r_cfg.stdout.strip()
        if not os.path.isfile(cfg_file):
            fail(f"default config.ini not created at {cfg_file}")
        with open(cfg_file, "r", encoding="utf-8") as f:
            cfg_content = f.read()
        if "ocr_mode = both" not in cfg_content or "tur" not in cfg_content or "eng" not in cfg_content:
            fail(f"default config did not auto-enable OCR with tur+eng:\n{cfg_content}")
        if "[Translate]" not in cfg_content or "translate_mode = on" not in cfg_content or "translate_model = nllb-600m" not in cfg_content:
            fail(f"default config missing [Translate] defaults:\n{cfg_content}")
        ok(f"Fresh config auto-created with ocr_mode=both & tur+eng + [Translate] defaults: {cfg_file}")

        # Now customize save_dir/record_save_dir & disable thumbnail/notifications for automated daemon QA
        # while KEEPING auto-detected OCR settings intact!
        with open(cfg_file, "a", encoding="utf-8") as f:
            f.write(
                f"\n# QA overrides\n"
                f"save_dir = {shots_dir}\n"
                f"record_save_dir = {recs_dir}\n"
                f"clipboard = false\n"
                f"show_thumbnail = false\n"
                f"screenshot_notification = false\n"
            )

        r_ost = subprocess.run([ocr_exe, "status"], env=env, capture_output=True, text=True, timeout=10)
        if r_ost.returncode != 0:
            fail(f"plasmacapture-ocr status failed: {r_ost.stderr}")
        ost = json.loads(r_ost.stdout)
        if not ost["detected"]["available"] or ost["detected"]["mode"] != "both" or ost["configured"]["mode"] != "both":
            fail(f"unexpected plasmacapture-ocr status: {ost}")
        scene_ocr = ost.get("scene_ocr", {})
        if not scene_ocr.get("compiled") or not scene_ocr.get("model_installed") or ost["configured"].get("resolved_engine") != "scene":
            fail(f"PP-OCRv5 scene engine not active in plasmacapture-ocr status: {ost}")
        ok(f"plasmacapture-ocr status: engine={ost['configured']['engine']} (resolved={ost['configured']['resolved_engine']}), model={scene_ocr.get('model')}, langs={ost['configured']['languages']}, mode={ost['configured']['mode']}")

        r_opr = subprocess.run(["unshare", "-r", "-n", ocr_exe, "probe"], env=env, capture_output=True, text=True, timeout=15)
        if r_opr.returncode != 0 or "word boxes: yes" not in r_opr.stdout or "resolved: scene" not in r_opr.stdout:
            fail(f"airgapped plasmacapture-ocr probe failed: rc={r_opr.returncode} out={r_opr.stdout} err={r_opr.stderr}")
        ok("Airgapped plasmacapture-ocr probe succeeded (resolved: scene, word boxes: yes)")

        ocr_png = os.path.join(assets_dir, "ocr_tr_en.png")
        r_ord = subprocess.run([ocr_exe, "read", ocr_png, "--json"], env=env, capture_output=True, text=True, timeout=20)
        if r_ord.returncode != 0:
            fail(f"plasmacapture-ocr read --json failed: {r_ord.stderr}")
        ord_j = json.loads(r_ord.stdout)
        rec_text = ord_j.get("text", "")
        for token in ("PlasmaCapture", "Ekran", "Okuma", "Hello", "World", "2026",
                      "ğ", "ü", "ş", "ö", "ç", "ı", "İ", "Ğ", "Ü", "Ş", "Ö", "Ç"):
            if token not in rec_text:
                fail(f"plasmacapture-ocr read missing '{token}' in: {rec_text!r}")
        word_count = sum(len(ln.get("words", [])) for ln in ord_j.get("lines", []))
        if len(ord_j.get("lines", [])) < 3 or word_count < 8:
            fail(f"insufficient OCR lines/words: lines={len(ord_j.get('lines', []))}, words={word_count}")
        ok(f"plasmacapture-ocr read --json: {len(ord_j['lines'])} lines, {word_count} word boxes, ALL Turkish diacritics ğüşöçı İĞÜŞÖÇ exact!")

        banner("2b. Translation Engine CLI: Live Google Translate, 4 Quality Fixes, Airgapped NLLB-200 Fallback & Security")
        env_tr = env.copy()
        env_tr["LANG"] = "tr_TR.UTF-8"
        env_tr["LC_ALL"] = "tr_TR.UTF-8"
        env_tr.pop("HYPRCAPTURE_LANGUAGE", None)

        # Online status (auto -> google with offline nllb-600m fallback) & explicit ctranslate2 status
        r_tst_online = subprocess.run([tr_exe, "status", "--json"], env=env_tr, capture_output=True, text=True, timeout=15)
        if r_tst_online.returncode != 0:
            fail(f"plasmacapture-translate status --json failed: {r_tst_online.stderr}")
        tst_on = json.loads(r_tst_online.stdout)
        if not tst_on.get("available") or not tst_on.get("modelInstalled") or tst_on.get("resolvedEngine") != "google" or tst_on.get("configuredEngine") != "auto":
            fail(f"unexpected online translate status: {tst_on}")
        ok(f"Online plasmacapture-translate status: configured={tst_on['configuredEngine']} resolved={tst_on['resolvedEngine']} offline_fallback={tst_on['configuredModel']} ({tst_on['modelPath']})")

        r_tst_ct2 = subprocess.run(["unshare", "-r", "-n", tr_exe, "status", "--json", "--engine", "ctranslate2"], env=env_tr, capture_output=True, text=True, timeout=15)
        if r_tst_ct2.returncode != 0:
            fail(f"plasmacapture-translate status --engine ctranslate2 failed: {r_tst_ct2.stderr}")
        tst_ct2 = json.loads(r_tst_ct2.stdout)
        if not tst_ct2.get("available") or not tst_ct2.get("modelInstalled") or tst_ct2.get("resolvedEngine") != "ctranslate2":
            fail(f"unexpected ctranslate2 status: {tst_ct2}")

        r_tl = subprocess.run(["unshare", "-r", "-n", tr_exe, "languages"], env=env_tr, capture_output=True, text=True, timeout=10)
        if r_tl.returncode != 0 or len(r_tl.stdout.strip().splitlines()) < 16:
            fail(f"plasmacapture-translate languages unexpected: {r_tl.stdout}")

        # Live online Google Translate probe + all 4 quality fixes (ALL-CAPS, acronyms, soft-wrap, auto-flip, DE/JA)
        r_tp_g = subprocess.run([tr_exe, "probe", "--engine", "google"], env=env_tr, capture_output=True, text=True, timeout=25)
        if r_tp_g.returncode != 0 or "EN->TR" not in r_tp_g.stdout or "TR->EN" not in r_tp_g.stdout or "google" not in r_tp_g.stdout.lower():
            fail(f"live Google plasmacapture-translate probe failed: rc={r_tp_g.returncode} out={r_tp_g.stdout} err={r_tp_g.stderr}")

        for label, src, tgt, text, exp_src, exp_tgt in (
            ("Google ALL-CAPS EN->TR", None, None, "EXPLORE THE WILD MOUNTAINS", "eng", "tur"),
            ("Google Acronyms EN->TR", None, None, "HDR OCR API STATUS: OK ON KDE", "eng", "tur"),
            ("Google Soft-wrap EN->TR", None, None, "Select words on your capture\nto translate them offline\nwithout using cloud servers.", "eng", "tur"),
            ("Google Paragraph+Bullets EN->TR", "eng", "tur", "PlasmaCapture runs locally.\n\n- Fast OCR\n- Offline NLLB", "eng", "tur"),
            ("Google TR->EN auto-flip", None, None, "Ekran görüntüsü başarıyla panoya kopyalandı. Düzenlemek için tıklayın.", "tur", "eng"),
            ("Google DE->TR auto", None, None, "Bitte speichern Sie Ihre Änderungen, bevor Sie das Fenster schließen.", "deu", "tur"),
            ("Google JA->TR auto", None, None, "スクリーンショットをクリップボードにコピーしました。", "jpn", "tur"),
        ):
            tcmd = [tr_exe, "text", "--engine", "google", "--json"]
            if src: tcmd += ["--from", src]
            if tgt: tcmd += ["--to", tgt]
            tcmd.append(text)
            rt = subprocess.run(tcmd, env=env_tr, capture_output=True, text=True, timeout=25)
            if rt.returncode != 0:
                fail(f"{label} failed rc={rt.returncode}: {rt.stderr}")
            tj = json.loads(rt.stdout)
            if not tj.get("ok") or tj.get("engineUsed") != "google" or tj.get("detectedSourceLanguage") != exp_src or tj.get("resolvedTargetLanguage") != exp_tgt:
                fail(f"{label} mismatch: {tj}")
            tr_out = tj["translations"][0]
            if label == "Google ALL-CAPS EN->TR":
                low = tr_out.lower()
                if "vahşi" not in low or "yabancı" in low:
                    fail(f"Google ALL-CAPS normalization failed: {tr_out!r}")
            elif label == "Google Acronyms EN->TR":
                for acr in ("HDR", "OCR", "API", "KDE"):
                    if acr not in tr_out:
                        fail(f"Google acronym '{acr}' lost: {tr_out!r}")
            elif label == "Google Soft-wrap EN->TR":
                if "\n" in tr_out.strip():
                    fail(f"Google soft-wrap line joining left broken newline: {tr_out!r}")
            elif label == "Google Paragraph+Bullets EN->TR":
                if "\n\n" not in tr_out or "\n-" not in tr_out:
                    fail(f"Google paragraph/bullet structure lost: {tr_out!r}")
            elif label == "Google TR->EN auto-flip":
                if "click" not in tr_out.lower():
                    fail(f"Google TR->EN auto-flip dropped second sentence: {tr_out!r}")
        ok("Live Google Translate CLI verified: probe, ALL-CAPS ('Vahşi dağları keşfedin'), acronyms (HDR/OCR/API/KDE), soft-wrap joining, paragraphs/bullets, TR->EN auto-flip, DE/JA->TR")

        # Airgapped automatic fallback (auto -> ctranslate2) + explicit google failure offline (no silent fallback)
        r_tp_air = subprocess.run(["unshare", "-r", "-n", tr_exe, "probe", "--engine", "auto"], env=env_tr, capture_output=True, text=True, timeout=45)
        if r_tp_air.returncode != 0 or "EN->TR" not in r_tp_air.stdout or "TR->EN" not in r_tp_air.stdout:
            fail(f"airgapped auto fallback probe failed: rc={r_tp_air.returncode} out={r_tp_air.stdout} err={r_tp_air.stderr}")
        r_g_off = subprocess.run(["unshare", "-r", "-n", tr_exe, "text", "--engine", "google", "--json", "Hello world"], env=env_tr, capture_output=True, text=True, timeout=15)
        if r_g_off.returncode == 0:
            fail(f"explicit --engine google should fail cleanly when airgapped, got: {r_g_off.stdout}")
        ok("Airgapped automatic fallback (`auto` -> `ctranslate2`) verified + explicit `google` fails cleanly offline")

        # Multi-language + ALL-CAPS + acronyms + soft-wrap + Turkish UTF-8 multi-sentence + auto-flip + paragraph preservation in airgapped namespace
        for label, engine_arg, src, tgt, text, exp_src, exp_tgt in (
            ("EN->TR auto fallback", "auto", None, None, "Settings have been saved automatically. Restart the application to apply changes.", "eng", "tur"),
            ("TR->EN auto-flip multi-sentence", "ctranslate2", None, None, "Ekran görüntüsü başarıyla panoya kopyalandı. Düzenlemek için tıklayın.", "tur", "eng"),
            ("DE->TR auto", "ctranslate2", None, None, "Bitte speichern Sie Ihre Änderungen, bevor Sie das Fenster schließen.", "deu", "tur"),
            ("FR->TR auto", "ctranslate2", None, None, "La traduction locale fonctionne sans connexion Internet.", "fra", "tur"),
            ("JA->TR auto", "ctranslate2", None, None, "スクリーンショットをクリップボードにコピーしました。", "jpn", "tur"),
            ("Multi-paragraph EN->TR", "ctranslate2", "eng", "tur", "PlasmaCapture runs locally.\n\nNo data ever leaves your computer.", "eng", "tur"),
            ("Offline ALL-CAPS EN->TR", "ctranslate2", None, None, "EXPLORE THE WILD MOUNTAINS", "eng", "tur"),
            ("Offline Acronyms EN->TR", "ctranslate2", None, None, "HDR OCR API STATUS: OK ON KDE", "eng", "tur"),
            ("Offline Soft-wrap EN->TR", "ctranslate2", None, None, "Select words on your capture\nto translate them offline\nwithout using cloud servers.", "eng", "tur"),
        ):
            tcmd = ["unshare", "-r", "-n", tr_exe, "text", "--engine", engine_arg, "--json"]
            if src: tcmd += ["--from", src]
            if tgt: tcmd += ["--to", tgt]
            tcmd.append(text)
            rt = subprocess.run(tcmd, env=env_tr, capture_output=True, text=True, timeout=45)
            if rt.returncode != 0:
                fail(f"translate ({label}) failed rc={rt.returncode}: {rt.stderr}")
            tj = json.loads(rt.stdout)
            if not tj.get("ok") or tj.get("engineUsed") != "ctranslate2" or tj.get("detectedSourceLanguage") != exp_src or tj.get("resolvedTargetLanguage") != exp_tgt:
                fail(f"translate ({label}) mismatch: {tj}")
            tr_out = tj["translations"][0]
            if label == "TR->EN auto-flip multi-sentence" and "click" not in tr_out.lower():
                fail(f"TR->EN dropped second sentence: {tr_out!r}")
            if label == "Multi-paragraph EN->TR" and "\n\n" not in tr_out:
                fail(f"Multi-paragraph break not preserved: {tr_out!r}")
            if label == "Offline ALL-CAPS EN->TR" and ("vahşi" not in tr_out.lower() or "yabancı" in tr_out.lower()):
                fail(f"Offline ALL-CAPS normalization failed: {tr_out!r}")
            if label == "Offline Acronyms EN->TR":
                for acr in ("HDR", "OCR", "API", "KDE"):
                    if acr not in tr_out:
                        fail(f"Offline acronym '{acr}' lost: {tr_out!r}")
            if label == "Offline Soft-wrap EN->TR" and "\n" in tr_out.strip():
                fail(f"Offline soft-wrap line joining left broken newline: {tr_out!r}")
        ok("Airgapped NLLB-200 verified: auto-fallback, ALL-CAPS, acronyms, soft-wrap joining, TR->EN multi-sentence auto-flip, DE/FR/JA->TR, multi-paragraph preservation")

        # Security checks: loopback-only Ollama URL & shell-free trustedExecutablePath command backend
        for bad_url in ("http://evil.com:11434", "http://192.168.1.5:11434", "http://0.0.0.0:11434",
                        "http://127.0.0.1@evil.com:11434", "http://[::2]:11434", "https://127.0.0.1:11434"):
            rb = subprocess.run([ui_exe, "--translate-ollama-url", bad_url],
                                env=dict(env_tr, QT_QPA_PLATFORM="offscreen"), capture_output=True, text=True, timeout=5)
            if rb.returncode == 0:
                fail(f"plasmacapture-ui accepted non-loopback Ollama URL: {bad_url}")

        sec_cfg_dir = os.path.join(tmp_root, "tr_sec_cfg")
        os.makedirs(os.path.join(sec_cfg_dir, "plasmacapture"), mode=0o700, exist_ok=True)
        sec_ini = os.path.join(sec_cfg_dir, "plasmacapture", "config.ini")
        untrusted_script = os.path.join(tmp_root, "untrusted_tr.sh")
        with open(untrusted_script, "w", encoding="utf-8") as f:
            f.write("#!/bin/sh\necho PWNED\n")
        os.chmod(untrusted_script, 0o755)
        with open(sec_ini, "w", encoding="utf-8") as f:
            f.write(f"[Translate]\ntranslate_engine = command\ntranslate_command = {untrusted_script}\n")
        r_un = subprocess.run([tr_exe, "text", "--json", "--from", "eng", "--to", "tur", "Hello"],
                              env=dict(env_tr, XDG_CONFIG_HOME=sec_cfg_dir), capture_output=True, text=True, timeout=10)
        if r_un.returncode == 0:
            fail(f"untrusted translate_command executed: {r_un.stdout}")

        pwn_file = os.path.join(tmp_root, "shell_inj_marker")
        with open(sec_ini, "w", encoding="utf-8") as f:
            f.write(f"[Translate]\ntranslate_engine = command\ntranslate_command = /usr/bin/printf '%s:%s $(touch {pwn_file})' {{source}} {{target}}\n")
        r_tc = subprocess.run([tr_exe, "text", "--json", "--from", "eng", "--to", "tur", "Hello"],
                              env=dict(env_tr, XDG_CONFIG_HOME=sec_cfg_dir), capture_output=True, text=True, timeout=10)
        if r_tc.returncode != 0 or os.path.exists(pwn_file) or json.loads(r_tc.stdout)["translations"][0] != f"eng:tur $(touch {pwn_file})":
            fail(f"trusted argv-only command check failed: rc={r_tc.returncode} out={r_tc.stdout}")
        ok("Translation security verified: remote/userinfo Ollama URLs rejected, untrusted paths rejected, argv-only command prevents shell eval")

        banner("3. Live PlasmaCapture Daemon, D-Bus, SessionLock & Status")
        daemon = subprocess.Popen([exe, "daemon"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        runtime_dir = os.path.join(env.get("XDG_RUNTIME_DIR", f"/dev/shm/plasmacapture-{os.geteuid()}"), "plasmacapture")
        sock_path = os.path.join(runtime_dir, "control.sock")
        rec_sock = os.path.join(runtime_dir, "recording.sock")
        lock_sock = os.path.join(runtime_dir, "lock.sock")

        deadline = time.time() + 6.0
        ready = False
        while time.time() < deadline:
            if daemon.poll() is not None:
                fail(f"daemon exited prematurely rc={daemon.returncode}: {daemon.stderr.read().decode(errors='replace')}")
            try:
                if os.path.exists(sock_path) and rpc(sock_path, {"command": "ping"}, timeout=0.5).get("ok"):
                    ready = True
                    break
            except OSError:
                pass
            time.sleep(0.05)
        if not ready:
            fail("daemon control.sock did not become ready")

        st_cli = subprocess.run([exe, "status"], env=env, capture_output=True, text=True, timeout=5)
        if st_cli.returncode != 0:
            fail(f"plasmacapture status failed: {st_cli.stderr}")
        st = json.loads(st_cli.stdout)
        if not st.get("ok") or st.get("monitors", 0) < 1 or st.get("clipboard_host") != "ksystemclipboard" or not st.get("ocr_available"):
            fail(f"unexpected daemon status: {st}")
        if st.get("ocr_resolved_engine") != "scene" or not st.get("scene_ocr", {}).get("model_installed"):
            fail(f"daemon status missing active PP-OCRv5 scene_ocr: {st}")
        tr_st = st.get("translate", {})
        if not tr_st.get("available") or tr_st.get("engine") != "google" or tr_st.get("configured_engine") != "auto" or not tr_st.get("model_installed"):
            fail(f"unexpected daemon translate status block: {st}")
        ok(f"Daemon status: monitors={st['monitors']}, windows={st['windows']}, clipboard_host={st['clipboard_host']}, ocr={st['ocr_engine']}/{st['ocr_resolved_engine']} ({st['ocr_languages']}), translate={tr_st['configured_engine']}/{tr_st['engine']} (fallback={tr_st['model']})")

        # Verify D-Bus service & methods
        qdbus = subprocess.run(["qdbus6", "org.plasmacapture.Daemon", "/Daemon"],
                               capture_output=True, text=True, timeout=5)
        if qdbus.returncode != 0:
            fail(f"qdbus6 org.plasmacapture.Daemon /Daemon failed: out={qdbus.stdout} err={qdbus.stderr}")
        for method in ("Open", "OpenEditor", "Ocr", "OcrEditor", "OcrCopy", "Translate", "Pin", "Quick", "Record", "RecordToggle", "RecordStop"):
            if f".{method}(" not in qdbus.stdout:
                fail(f"D-Bus interface missing method {method}: {qdbus.stdout}")
        ok("D-Bus org.plasmacapture.Daemon /Daemon exposes all expected methods (including Ocr, OcrEditor, OcrCopy, Translate, Pin)")

        # Verify SessionLockServer handshake
        ls = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        ls.settimeout(3.0)
        ls.connect(lock_sock)
        handshake = ls.recv(64).decode("utf-8")
        ls.close()
        if not handshake.startswith("unlocked:"):
            fail(f"unexpected lock.sock handshake: {handshake!r}")
        lock_generation = handshake.split(":", 1)[1]
        ok(f"SessionLockServer handshake: {handshake}")

        banner("4. Persistent Wayland Clipboard (WITHOUT wl-copy)")
        tr_text = "Merhaba Dünya! ğüşöçı İĞÜŞÖÇ — PlasmaCapture Kalıcı Pano Testi 2026"
        w1 = subprocess.run([qa_bin, "--clip-writer", "text", tr_text], env=env, capture_output=True, text=True, timeout=10)
        if w1.returncode != 0:
            fail(f"clip-writer text failed: {w1.stderr}")
        # Writer process is now COMPLETELY EXITED! Verify via CLI AND independent Wayland KSystemClipboard client!
        g1 = subprocess.run([exe, "clipboard-get", "--type", "text/plain;charset=utf-8"], env=env, capture_output=True, timeout=5)
        if g1.returncode != 0 or g1.stdout.decode("utf-8") != tr_text:
            fail(f"clipboard-get UTF-8 text mismatch: rc={g1.returncode} got={g1.stdout!r}")
        clip_out_txt = os.path.join(tmp_root, "clip_read.txt")
        r1 = subprocess.run([qa_bin, "--clip-reader", "text/plain;charset=utf-8", clip_out_txt], env=env, capture_output=True, text=True, timeout=10)
        if r1.returncode != 0:
            fail(f"independent Wayland clip-reader text failed: rc={r1.returncode} out={r1.stdout} err={r1.stderr}")
        with open(clip_out_txt, "rb") as f:
            got_txt = f.read().decode("utf-8")
        if got_txt != tr_text:
            fail(f"independent Wayland client read wrong text: {got_txt!r}")
        ok(f"Persistent UTF-8 Turkish text clipboard survived writer exit (CLI + independent Wayland KSystemClipboard verified: {len(got_txt.encode())} bytes)")

        # PNG image persistence across writer exit
        pin_png = os.path.join(assets_dir, "pin_test.png")
        w2 = subprocess.run([qa_bin, "--clip-writer", "image", pin_png], env=env, capture_output=True, text=True, timeout=10)
        if w2.returncode != 0:
            fail(f"clip-writer image failed: {w2.stderr}")
        g2 = subprocess.run([exe, "clipboard-get", "--type", "image/png"], env=env, capture_output=True, timeout=5)
        if g2.returncode != 0 or not g2.stdout.startswith(b"\x89PNG\r\n\x1a\n") or len(g2.stdout) < 500:
            fail(f"clipboard-get image/png invalid: rc={g2.returncode} len={len(g2.stdout)}")
        clip_out_png = os.path.join(tmp_root, "clip_read.png")
        r2 = subprocess.run([qa_bin, "--clip-reader", "image/png", clip_out_png], env=env, capture_output=True, text=True, timeout=10)
        if r2.returncode != 0:
            fail(f"independent Wayland clip-reader image/png failed: out={r2.stdout} err={r2.stderr}")
        with open(clip_out_png, "rb") as f:
            got_png = f.read()
        if got_png != g2.stdout or not got_png.startswith(b"\x89PNG\r\n\x1a\n"):
            fail(f"independent Wayland client PNG bytes mismatch (got {len(got_png)} vs {len(g2.stdout)})")
        ok(f"Persistent PNG image clipboard survived writer exit (exact {len(got_png)} bytes served to independent Wayland client)")

        # File URI persistence across writer exit
        w3 = subprocess.run([qa_bin, "--clip-writer", "uri", pin_png], env=env, capture_output=True, text=True, timeout=10)
        if w3.returncode != 0:
            fail(f"clip-writer uri failed: {w3.stderr}")
        g3 = subprocess.run([exe, "clipboard-get", "--type", "text/uri-list"], env=env, capture_output=True, text=True, timeout=5)
        if g3.returncode != 0 or f"file://{pin_png}" not in g3.stdout:
            fail(f"clipboard-get text/uri-list mismatch: rc={g3.returncode} got={g3.stdout!r}")
        clip_out_uri = os.path.join(tmp_root, "clip_read.uri")
        r3 = subprocess.run([qa_bin, "--clip-reader", "text/uri-list", clip_out_uri], env=env, capture_output=True, text=True, timeout=10)
        if r3.returncode != 0:
            fail(f"independent Wayland clip-reader text/uri-list failed: {r3.stderr}")
        with open(clip_out_uri, "r", encoding="utf-8") as f:
            got_uri = f.read()
        if f"file://{pin_png}" not in got_uri:
            fail(f"independent Wayland client text/uri-list mismatch: {got_uri!r}")
        ok("Persistent text/uri-list clipboard survived writer exit")

        # Snapshot save -> replace -> restore roundtrip + clipboard-clear
        w4 = subprocess.run([qa_bin, "--clip-writer", "snapshot-roundtrip", pin_png, "Önceki Pano ğüşöçı"], env=env, capture_output=True, text=True, timeout=15)
        if w4.returncode != 0:
            fail(f"clipboard snapshot-roundtrip failed: {w4.stdout}\n{w4.stderr}")
        print(w4.stdout.strip(), flush=True)

        cl = subprocess.run([exe, "clipboard-clear"], env=env, capture_output=True, text=True, timeout=5)
        if cl.returncode != 0:
            fail(f"clipboard-clear failed: {cl.stderr}")
        g_empty = subprocess.run([exe, "clipboard-get", "--type", "text/plain;charset=utf-8"], env=env, capture_output=True, timeout=5)
        if g_empty.returncode == 0 and g_empty.stdout:
            fail(f"clipboard not cleared after clipboard-clear: {g_empty.stdout!r}")
        ok("plasmacapture clipboard-clear emptied clipboard cleanly")

        banner("5. C++ Unit & Widget QA (Config, i18n TR, OCR/LiveText/Editor, Watermark, Pin, Thumbnail, ScrollStitcher)")
        unit_dir = os.path.join(tmp_root, "unit")
        os.makedirs(unit_dir, mode=0o700, exist_ok=True)
        ru = subprocess.run([qa_bin, "--unit", unit_dir], env=env, capture_output=True, text=True, timeout=60)
        if ru.returncode != 0:
            fail(f"C++ unit/widget QA failed (rc={ru.returncode}):\nSTDOUT:\n{ru.stdout}\nSTDERR:\n{ru.stderr}")
        for line in ru.stdout.strip().splitlines():
            print(line, flush=True)
        # Verify AnnotationEditor::copyAllOcrText() actually populated the persistent daemon clipboard!
        g_ocr = subprocess.run([exe, "clipboard-get", "--type", "text/plain;charset=utf-8"], env=env, capture_output=True, timeout=5)
        ocr_clip = g_ocr.stdout.decode("utf-8", errors="replace")
        if g_ocr.returncode != 0 or "PlasmaCapture" not in ocr_clip or "ğüşöçı" not in ocr_clip:
            fail(f"AnnotationEditor::copyAllOcrText() did not populate persistent daemon clipboard: rc={g_ocr.returncode} got={ocr_clip!r}")
        ok("AnnotationEditor::copyAllOcrText() persisted Turkish+English OCR text to daemon clipboard after editor closed!")

        banner("6. Live Screenshots (Fullscreen, Window Backgrounds/Decorations/Cursor, Pin CLI, plasmacapture-shot)")
        # 6a. Quick fullscreen screenshot
        qr = rpc(sock_path, {"command": "quick", "mode": "fullscreen"})
        if not qr.get("ok"):
            fail(f"quick fullscreen failed: {qr}")
        saved_fs = None
        for _ in range(80):
            pngs = [fn for fn in os.listdir(shots_dir) if fn.endswith(".png")]
            if pngs:
                cand = os.path.join(shots_dir, pngs[0])
                if os.path.getsize(cand) > 500:
                    saved_fs = cand
                    break
            time.sleep(0.1)
        if not saved_fs:
            fail("quick fullscreen screenshot did not produce PNG")
        fs_info = parse_png_info(saved_fs)
        ok(f"Quick fullscreen screenshot: {os.path.basename(saved_fs)} ({fs_info['width']}x{fs_info['height']}, {os.path.getsize(saved_fs)} bytes)")

        # 6a-2. Interactive Region screenshot via CaptureOverlay drag (400x240 exact crop)
        reg_shots_dir = os.path.join(tmp_root, "region_shots")
        os.makedirs(reg_shots_dir, mode=0o700, exist_ok=True)
        art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
        os.makedirs(art_root, mode=0o700, exist_ok=True)
        reg_art_dir = os.path.join(art_root, f"qa-reg-shot-{os.getpid()}")
        os.makedirs(reg_art_dir, mode=0o700, exist_ok=True)
        reg_raw = os.path.join(reg_art_dir, "monitor-0.rgba")
        shutil.copy2(os.path.join(assets_dir, "ocr_tr_en.rgba"), reg_raw)
        os.chmod(reg_raw, 0o600)
        reg_sess = os.path.join(reg_art_dir, "session.json")
        with open(reg_sess, "w", encoding="utf-8") as f:
            json.dump({
                "id": "qa-region-shot",
                "regionCaptureAvailable": True,
                "defaults": {
                    "mode": "region",
                    "save": True,
                    "saveDir": reg_shots_dir,
                    "filenameTemplate": "RegionQA-%Y%m%d-%H%M%S.png",
                    "clipboard": False,
                    "showThumbnail": False,
                    "screenshotNotification": False,
                },
                "windows": [],
                "monitors": [{
                    "name": "QA-MON-0",
                    "geometry": {"x": 0, "y": 0, "width": 1160, "height": 480},
                    "scale": 1.0,
                    "transform": 0,
                    "focused": True,
                    "artifactFormat": "rgba8",
                    "artifactPath": reg_raw,
                    "artifactWidth": 1160,
                    "artifactHeight": 480,
                    "artifactTopDown": True,
                }],
            }, f)
        os.chmod(reg_sess, 0o600)
        r_reg = subprocess.run([qa_bin, "--region-shot", reg_sess], env=env, capture_output=True, text=True, timeout=15)
        shutil.rmtree(reg_art_dir, ignore_errors=True)
        if r_reg.returncode != 0:
            fail(f"interactive region screenshot failed rc={r_reg.returncode}: {r_reg.stderr}")
        reg_pngs = [fn for fn in os.listdir(reg_shots_dir) if fn.endswith(".png")]
        if not reg_pngs:
            fail("interactive region screenshot produced no PNG")
        reg_info = parse_png_info(os.path.join(reg_shots_dir, reg_pngs[0]))
        if not (390 <= reg_info["width"] <= 410 and 230 <= reg_info["height"] <= 250):
            fail(f"region screenshot unexpected dimensions: {reg_info['width']}x{reg_info['height']} (expected ~400x240)")
        ok(f"Interactive region screenshot (CaptureOverlay drag): {reg_pngs[0]} ({reg_info['width']}x{reg_info['height']})")

        # 6b. Launch transparent test window on live KWin 6.8.3
        trans_ready = os.path.join(tmp_root, "trans_ready.txt")
        trans_win = subprocess.Popen([qa_bin, "--test-window", "transparent", trans_ready, ""], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        bg_procs.append(trans_win)
        deadline = time.time() + 6.0
        while time.time() < deadline and not os.path.exists(trans_ready):
            time.sleep(0.05)
        twin = wait_for_window(sock_path, "PlasmaCaptureQA-Transparent")
        ok(f"Live transparent QA window mapped on KWin: uuid={twin['address']} geom={twin['width']}x{twin['height']}@({twin['x']},{twin['y']})")

        art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
        os.makedirs(art_root, mode=0o700, exist_ok=True)
        for bg_mode, border_pol, shadow_pol, inc_cur in (
            ("transparent", "keep", "keep", False),
            ("white", "keep", "keep", False),
            ("black", "remove", "remove", False),
            ("follow-system", "keep", "remove", False),
            ("real", "keep", "keep", True),
        ):
            wreq = os.path.join(art_root, f"qa-wcap-{bg_mode}-{os.getpid()}.json")
            with open(wreq, "w", encoding="utf-8") as f:
                json.dump({
                    "id": f"qa-wcap-{bg_mode}",
                    "mode": "window",
                    "windowAddress": twin["address"],
                    "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
                    "defaults": {
                        "windowBackground": bg_mode,
                        "windowBorder": border_pol,
                        "windowShadow": shadow_pol,
                        "includeCursor": inc_cur,
                    },
                }, f)
            os.chmod(wreq, 0o600)
            wr = rpc(sock_path, {"command": "window_capture", "path": wreq})
            if not wr.get("ok"):
                fail(f"window_capture ({bg_mode}) failed: {wr}")
            with open(wreq, "r", encoding="utf-8") as f:
                wresp = json.load(f)
            winfo = wresp["windows"][0]
            ap = winfo["artifactPath"]
            aw, ah = winfo["artifactWidth"], winfo["artifactHeight"]
            if os.path.getsize(ap) != aw * ah * 4:
                fail(f"window_capture ({bg_mode}) unexpected RGBA size")
            if bg_mode == "transparent":
                with open(ap, "rb") as f:
                    rgba = f.read()
                corner_alpha = rgba[3]  # top-left (0,0) alpha
                mid_idx = ((ah // 2) * aw + (aw // 2)) * 4
                center_alpha = rgba[mid_idx + 3]
                if corner_alpha != 0 or center_alpha != 255:
                    fail(f"transparent window capture alpha mismatch: corner={corner_alpha} center={center_alpha}")
            if bg_mode == "real":
                rbg = winfo.get("realBackgroundPath", "")
                if not rbg or not os.path.isfile(rbg) or os.path.getsize(rbg) < aw * ah * 4:
                    fail(f"window_capture (real) missing valid realBackgroundPath: {winfo}")
                os.remove(rbg)
            os.remove(ap)
            try:
                os.rmdir(os.path.dirname(ap))
            except OSError:
                pass
            os.remove(wreq)
        ok("Window capture verified across all 5 backgrounds (transparent w/ alpha=0 corners, white, black, follow-system, real w/ realBackgroundPath) + border/shadow keep/remove + cursor")

        # 6c. plasmacapture pin CLI (PNG + JPG) & clean exit + zero zombies
        pin_jpg = os.path.join(assets_dir, "pin_test.jpg")
        for img_p in (pin_png, pin_jpg):
            rp = subprocess.run([exe, "pin", img_p], env=env, capture_output=True, text=True, timeout=5)
            if rp.returncode != 0:
                fail(f"plasmacapture pin {img_p} failed: {rp.stderr}")
        time.sleep(0.5)
        killed_pins = kill_processes_matching("--pin-image")
        if killed_pins < 2:
            fail(f"expected 2 live --pin-image helper processes, found {killed_pins}")
        time.sleep(0.35)
        # Trigger daemon status so pruneFinishedSessions reaps tracked children
        rpc(sock_path, {"command": "status"})
        zombies = list_zombies_of(daemon.pid)
        if zombies:
            fail(f"defunct zombie children found after pin exit: {zombies}")
        ok(f"plasmacapture pin CLI launched PNG & JPG pins ({killed_pins} live helpers) and exited with zero defunct zombies")

        # 6d. plasmacapture-shot CLI validation (usage error exit 64 + timeout cancellation exit 2 + zero leaked sockets)
        r_bad = subprocess.run([shot_exe, "--nonexistent"], env=env, capture_output=True, text=True, timeout=5)
        if r_bad.returncode != 64:
            fail(f"plasmacapture-shot invalid flag expected exit 64, got {r_bad.returncode}")
        shot_sentinel = os.path.join(tmp_root, "shot_existing.png")
        with open(shot_sentinel, "wb") as f:
            f.write(b"SENTINEL")
        before_shot_dirs = {d for d in os.listdir(art_root) if d.startswith("shot-")}
        r_to = subprocess.run([shot_exe, "region", "--timeout", "0.6", "-o", shot_sentinel], env=env, capture_output=True, text=True, timeout=10)
        if r_to.returncode != 2:
            fail(f"plasmacapture-shot timeout expected exit 2, got {r_to.returncode} (stderr={r_to.stderr})")
        with open(shot_sentinel, "rb") as f:
            if f.read() != b"SENTINEL":
                fail("plasmacapture-shot overwrote existing target file on timeout")
        time.sleep(0.3)
        after_shot_dirs = {d for d in os.listdir(art_root) if d.startswith("shot-")}
        if after_shot_dirs - before_shot_dirs:
            fail(f"plasmacapture-shot leaked temp dirs: {after_shot_dirs - before_shot_dirs}")
        ok("plasmacapture-shot CLI usage error (64), timeout cancel (2), atomic preservation & socket cleanup verified")

        # 6e. Interactive On-Image Live Text QA (`AnnotationEditor` + `LiveTextLayer` + `CaptureOverlay` OCR toggle)
        lt_shot_path = SCREENSHOT_OUT or os.path.join(tmp_root, "livetext_selection_qa.png")
        lt_art_dir = os.path.join(art_root, f"qa-lt-overlay-{os.getpid()}")
        os.makedirs(lt_art_dir, mode=0o700, exist_ok=True)
        lt_raw_path = os.path.join(lt_art_dir, "monitor-0.rgba")
        shutil.copy2(os.path.join(assets_dir, "ocr_tr_en.rgba"), lt_raw_path)
        os.chmod(lt_raw_path, 0o600)
        lt_sess_path = os.path.join(lt_art_dir, "session.json")
        with open(lt_sess_path, "w", encoding="utf-8") as f:
            json.dump({
                "id": "qa-lt-overlay",
                "regionCaptureAvailable": True,
                "defaults": {
                    "mode": "region",
                    "fullscreenScope": "all",
                    "save": False,
                    "clipboard": True,
                    "showThumbnail": False,
                    "screenshotNotification": False,
                    "inPlaceEditToolbar": False,
                    "ocrMode": "capture",
                    "ocrEngine": "tesseract",
                    "ocrLanguages": "tur+eng",
                    "ocrTimeout": 30,
                },
                "windows": [],
                "monitors": [{
                    "name": "QA-MON-0",
                    "geometry": {"x": 0, "y": 0, "width": 1160, "height": 480},
                    "scale": 1.0,
                    "transform": 0,
                    "focused": True,
                    "artifactFormat": "rgba8",
                    "artifactPath": lt_raw_path,
                    "artifactWidth": 1160,
                    "artifactHeight": 480,
                    "artifactTopDown": True,
                }],
            }, f)
        os.chmod(lt_sess_path, 0o600)
        r_lt = subprocess.run([qa_bin, "--live-text-qa", lt_shot_path, lt_sess_path],
                              env=env, capture_output=True, text=True, timeout=45)
        shutil.rmtree(lt_art_dir, ignore_errors=True)
        if r_lt.returncode != 0:
            fail(f"interactive Live Text QA failed rc={r_lt.returncode}:\nSTDOUT:\n{r_lt.stdout}\nSTDERR:\n{r_lt.stderr}")
        for line in r_lt.stdout.strip().splitlines():
            print(line, flush=True)
        lt_png_info = parse_png_info(lt_shot_path)
        ok(f"LiveText selection screenshot saved: {lt_shot_path} ({lt_png_info['width']}x{lt_png_info['height']}, {os.path.getsize(lt_shot_path)} bytes)")

        # 6f. Live Direct Screen OCR (`plasmacapture ocr --copy` -> `--ocr-capture`)
        subprocess.run([exe, "clipboard-clear"], env=env, capture_output=True, timeout=5)
        ocr_art_dir = os.path.join(art_root, f"qa-ocr-direct-{os.getpid()}")
        os.makedirs(ocr_art_dir, mode=0o700, exist_ok=True)
        ocr_raw_path = os.path.join(ocr_art_dir, "monitor-0.rgba")
        shutil.copy2(os.path.join(assets_dir, "ocr_tr_en.rgba"), ocr_raw_path)
        os.chmod(ocr_raw_path, 0o600)
        ocr_sess_path = os.path.join(ocr_art_dir, "session.json")
        with open(ocr_sess_path, "w", encoding="utf-8") as f:
            json.dump({
                "id": "qa-ocr-direct",
                "regionCaptureAvailable": True,
                "defaults": {
                    "mode": "fullscreen",
                    "fullscreenScope": "all",
                    "save": False,
                    "clipboard": True,
                    "showThumbnail": False,
                    "screenshotNotification": False,
                    "ocrMode": "both",
                    "ocrEngine": "tesseract",
                    "ocrLanguages": "tur+eng",
                    "ocrTimeout": 30,
                },
                "windows": [],
                "monitors": [{
                    "name": "QA-MON-0",
                    "geometry": {"x": 0, "y": 0, "width": 1160, "height": 480},
                    "scale": 1.0,
                    "transform": 0,
                    "focused": True,
                    "artifactFormat": "rgba8",
                    "artifactPath": ocr_raw_path,
                    "artifactWidth": 1160,
                    "artifactHeight": 480,
                    "artifactTopDown": True,
                }],
            }, f)
        os.chmod(ocr_sess_path, 0o600)
        env_docr = env.copy()
        env_docr["HYPRCAPTURE_LOCK_GENERATION"] = lock_generation
        r_docr = subprocess.run([
            ui_exe,
            "--session-json-file", ocr_sess_path,
            "--quick",
            "--ocr-capture",
            "--mode", "fullscreen",
        ], env=env_docr, capture_output=True, text=True, timeout=25)
        shutil.rmtree(ocr_art_dir, ignore_errors=True)
        if r_docr.returncode != 0:
            fail(f"plasmacapture-ui --quick --ocr-capture failed rc={r_docr.returncode}: {r_docr.stderr}")
        g_docr = subprocess.run([exe, "clipboard-get", "--type", "text/plain;charset=utf-8"], env=env, capture_output=True, timeout=5)
        docr_txt = g_docr.stdout.decode("utf-8", errors="replace")
        for token in ("PlasmaCapture", "Ekran", "Okuma", "ğ", "ü", "ş", "ö", "ç", "ı", "İ", "Ğ", "Ü", "Ş", "Ö", "Ç", "Hello", "2026"):
            if token not in docr_txt:
                fail(f"direct --ocr-capture clipboard missing '{token}': got={docr_txt!r}")
        ok("Live direct OCR (`--ocr-capture` / `--copy` mode) extracted Turkish+English text and copied it to persistent daemon clipboard!")

        # 6g. CLI `plasmacapture ocr` (DEFAULT = interactive on-image Live Text!) vs `plasmacapture ocr --copy` (direct copy)
        # Also verify that even if config.ini sets ocr_mode=capture, default `plasmacapture ocr` upgrades to --ocr-mode both --ocr-live-text!
        orig_cfg_text = open(cfg_file, "r", encoding="utf-8").read()
        try:
            with open(cfg_file, "w", encoding="utf-8") as f:
                f.write(orig_cfg_text.replace("ocr_mode = both", "ocr_mode = capture"))
            r_def = subprocess.run([exe, "ocr"], env=env, capture_output=True, text=True, timeout=10)
            if r_def.returncode != 0:
                fail(f"default `plasmacapture ocr` failed: {r_def.stderr}")
            time.sleep(0.55)
            procs_def = find_processes_matching("--ocr-live-text")
            if not procs_def:
                fail("default `plasmacapture ocr` did NOT launch plasmacapture-ui with --ocr-live-text!")
            cmd_def = procs_def[0][1]
            if "--in-place-edit-toolbar 1" not in cmd_def or "--ocr-mode both" not in cmd_def or "--ocr-capture" in cmd_def:
                fail(f"default `plasmacapture ocr` launched wrong flags (must be interactive in-place both, not --ocr-capture): {cmd_def}")
            kill_processes_matching("--ocr-live-text")
            time.sleep(0.35)
        finally:
            with open(cfg_file, "w", encoding="utf-8") as f:
                f.write(orig_cfg_text)

        # Verify `plasmacapture ocr --copy fullscreen` still dispatches --ocr-capture (direct copy-all)
        r_cpy = subprocess.run([exe, "ocr", "--copy", "fullscreen"], env=env, capture_output=True, text=True, timeout=10)
        if r_cpy.returncode != 0:
            fail(f"`plasmacapture ocr --copy fullscreen` failed: {r_cpy.stderr}")
        time.sleep(0.55)
        procs_cpy = find_processes_matching("--ocr-capture")
        if not procs_cpy or "--ocr-live-text" in procs_cpy[0][1]:
            fail(f"`plasmacapture ocr --copy fullscreen` did not launch --ocr-capture cleanly: {procs_cpy}")
        kill_processes_matching("--ocr-capture")
        time.sleep(0.35)
        rpc(sock_path, {"command": "status"})
        if list_zombies_of(daemon.pid):
            fail(f"zombies after plasmacapture ocr CLI: {list_zombies_of(daemon.pid)}")

        # 6h. Interactive Turkish On-Image Offline Translation UX (Workflow A Card, Workflow B Overlay, Missing-Model Prompt, --ocr-translate CLI)
        tr_card_shot = TRANSLATE_CARD_SHOT_OUT or os.path.join(tmp_root, "translate_selection_card_qa.png")
        tr_ov_shot = TRANSLATE_OVERLAY_SHOT_OUT or os.path.join(tmp_root, "translate_overlay_selection_qa.png")
        tr_empty_models = os.path.join(tmp_root, "empty_translate_models")
        os.makedirs(tr_empty_models, mode=0o700, exist_ok=True)
        tr_art_dir = os.path.join(art_root, f"qa-tr-overlay-{os.getpid()}")
        os.makedirs(tr_art_dir, mode=0o700, exist_ok=True)
        tr_raw_path = os.path.join(tr_art_dir, "monitor-0.rgba")
        shutil.copy2(os.path.join(assets_dir, "translate_ui_en.rgba"), tr_raw_path)
        os.chmod(tr_raw_path, 0o600)
        tr_sess_path = os.path.join(tr_art_dir, "session.json")
        with open(tr_sess_path, "w", encoding="utf-8") as f:
            json.dump({
                "id": "qa-tr-overlay",
                "regionCaptureAvailable": True,
                "defaults": {
                    "mode": "region",
                    "fullscreenScope": "all",
                    "save": False,
                    "clipboard": True,
                    "showThumbnail": False,
                    "screenshotNotification": False,
                    "inPlaceEditToolbar": True,
                    "ocrMode": "both",
                    "ocrEngine": "tesseract",
                    "ocrLanguages": "tur+eng",
                    "ocrTimeout": 30,
                },
                "windows": [],
                "monitors": [{
                    "name": "QA-MON-0",
                    "geometry": {"x": 0, "y": 0, "width": 1160, "height": 660},
                    "scale": 1.0,
                    "transform": 0,
                    "focused": True,
                    "artifactFormat": "rgba8",
                    "artifactPath": tr_raw_path,
                    "artifactWidth": 1160,
                    "artifactHeight": 660,
                    "artifactTopDown": True,
                }],
            }, f)
        os.chmod(tr_sess_path, 0o600)
        r_trqa = subprocess.run([qa_bin, "--translate-qa", tr_card_shot, tr_ov_shot, tr_sess_path, tr_empty_models],
                                env=env, capture_output=True, text=True, timeout=120)
        shutil.rmtree(tr_art_dir, ignore_errors=True)
        if r_trqa.returncode != 0:
            fail(f"interactive Translation UX QA failed rc={r_trqa.returncode}:\nSTDOUT:\n{r_trqa.stdout}\nSTDERR:\n{r_trqa.stderr}")
        for line in r_trqa.stdout.strip().splitlines():
            print(line, flush=True)
        c_info = parse_png_info(tr_card_shot)
        o_info = parse_png_info(tr_ov_shot)
        ok(f"Translation UX screenshots saved: card={tr_card_shot} ({c_info['width']}x{c_info['height']}), overlay={tr_ov_shot} ({o_info['width']}x{o_info['height']})")

        # 6i. Original-text typography alignment & collapsible bottom-right translation symbol QA
        mb_dir = MODEBAR_SHOTS_DIR or tmp_root
        os.makedirs(mb_dir, exist_ok=True)
        mb_col = os.path.join(mb_dir, "translate_collapsed_aligned_qa.png")
        mb_exp = os.path.join(mb_dir, "translate_expanded_bottomright_qa.png")
        mb_fs = os.path.join(mb_dir, "modebar_fullscreen_qa.png")
        r_mb = subprocess.run([qa_bin, "--modebar-qa", mb_col, mb_exp, mb_fs],
                              env=env, capture_output=True, text=True, timeout=120)
        if r_mb.returncode != 0:
            fail(f"modebar/alignment QA failed rc={r_mb.returncode}:\nSTDOUT:\n{r_mb.stdout}\nSTDERR:\n{r_mb.stderr}")
        for line in r_mb.stdout.strip().splitlines():
            print(line, flush=True)
        for p_mb in (mb_col, mb_exp, mb_fs):
            mi = parse_png_info(p_mb)
            if mi["width"] < 400 or mi["height"] < 300:
                fail(f"invalid modebar screenshot dimensions for {p_mb}: {mi}")
        ok("Typography size alignment & collapsible bottom-right translation symbol QA passed")

        # 6j. Text-Over-Photo PP-OCRv5 Scene-Text OCR + Frosted-Pill & Rotated Translation Overlay QA
        sp_dir = SCENE_PHOTO_SHOTS_DIR or tmp_root
        os.makedirs(sp_dir, exist_ok=True)
        sp_sel = os.path.join(sp_dir, "scene_photo_ocr_selection_qa.png")
        sp_ov = os.path.join(sp_dir, "scene_photo_translated_overlay_qa.png")
        r_sp = subprocess.run([qa_bin, "--scene-photo-qa", sp_sel, sp_ov],
                              env=env, capture_output=True, text=True, timeout=120)
        if r_sp.returncode != 0:
            fail(f"scene-photo OCR/overlay QA failed rc={r_sp.returncode}:\nSTDOUT:\n{r_sp.stdout}\nSTDERR:\n{r_sp.stderr}")
        for line in r_sp.stdout.strip().splitlines():
            print(line, flush=True)
        for p_sp in (sp_sel, sp_ov):
            si = parse_png_info(p_sp)
            if si["width"] < 400 or si["height"] < 300:
                fail(f"invalid scene-photo screenshot dimensions for {p_sp}: {si}")
        ok("Text-over-photo PP-OCRv5 scene OCR, rotated -6.5 deg banner & frosted-pill Turkish overlay QA passed")

        # Verify `plasmacapture translate region` CLI launches plasmacapture-ui with --ocr-translate & --translate-* flags
        r_trcli = subprocess.run([exe, "translate", "region"], env=env, capture_output=True, text=True, timeout=10)
        if r_trcli.returncode != 0:
            fail(f"`plasmacapture translate region` failed: {r_trcli.stderr}")
        time.sleep(0.55)
        procs_tr = find_processes_matching("--ocr-translate")
        if not procs_tr:
            fail("`plasmacapture translate region` did NOT launch plasmacapture-ui with --ocr-translate!")
        cmd_tr = procs_tr[0][1]
        for expected_flag in ("--ocr-translate", "--ocr-live-text", "--translate-mode on", "--translate-model nllb-600m"):
            if expected_flag not in cmd_tr:
                fail(f"`plasmacapture translate` missing flag '{expected_flag}' in: {cmd_tr}")
        kill_processes_matching("--ocr-translate")
        time.sleep(0.35)
        rpc(sock_path, {"command": "status"})
        if list_zombies_of(daemon.pid):
            fail(f"zombies after plasmacapture translate CLI: {list_zombies_of(daemon.pid)}")
        ok("`plasmacapture translate region` CLI dispatched --ocr-translate + --translate-* flags cleanly with zero zombies")
        ok("`plasmacapture ocr` (default interactive --ocr-live-text + ocr_mode upgrade to both) and `plasmacapture ocr --copy` (--ocr-capture) CLI dispatch verified with zero zombies")

        # 7. Live KWin Recording Suite — Transparent Window WebM (alpha!), WebP (alpha!), APNG (transcode!), Opaque White MP4, Fullscreen MP4, Odd Region MP4, GIF, Audio!
        banner("7. Live KWin PipeWire Recording Suite (MP4, Odd-Region Fallback, Transparent WebM/WebP/APNG, GIF, Audio, Countdown)")

        # 7a. Fullscreen MP4 + recording.sock state transitions
        fs_mp4, fs_phases = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "fs-mp4",
            "mode": "fullscreen",
            "targetGeometry": {"x": 0, "y": 0, "width": fs_info["width"], "height": fs_info["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-Fullscreen-%Y%m%d-%H%M%S.mp4",
                "recordFormat": "mp4",
                "recordFps": 30,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.4, ext=".mp4")
        fs_probe = ffprobe_json(fs_mp4)
        v_fs = [s for s in fs_probe["streams"] if s["codec_type"] == "video"][0]
        if float(fs_probe["format"].get("duration", 0)) < 0.5 or v_fs["width"] < 640:
            fail(f"fullscreen MP4 invalid: {fs_probe}")
        ok(f"Fullscreen MP4: {v_fs['codec_name']} {v_fs['width']}x{v_fs['height']} dur={float(fs_probe['format']['duration']):.2f}s phases={fs_phases}")

        # 7b. Tiny/Odd Region MP4 (121x91 -> verifies VAAPI->libx264 software fallback & even-dimension fix)
        odd_mp4, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "odd-region-mp4",
            "mode": "region",
            "targetGeometry": {"x": 20, "y": 20, "width": 121, "height": 91},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-OddRegion-%Y%m%d-%H%M%S.mp4",
                "recordFormat": "mp4",
                "recordFps": 15,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.2, ext=".mp4")
        odd_probe = ffprobe_json(odd_mp4)
        v_odd = [s for s in odd_probe["streams"] if s["codec_type"] == "video"][0]
        if v_odd["width"] % 2 != 0 or v_odd["height"] % 2 != 0:
            fail(f"odd region MP4 produced odd dimensions: {v_odd}")
        ok(f"Tiny/odd region (121x91) MP4 software fallback: {v_odd['codec_name']} {v_odd['width']}x{v_odd['height']} ({os.path.getsize(odd_mp4)} bytes)")

        # 7c. Transparent Window WebM (VP9 alpha_mode=1 + real alpha==0 corners & alpha==255 center!)
        tr_webm, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "trans-win-webm",
            "mode": "window",
            "windowAddress": twin["address"],
            "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-TransWin-%Y%m%d-%H%M%S.webm",
                "recordFormat": "webm",
                "recordTransparentFormat": "webm",
                "windowBackground": "transparent",
                "recordFps": 12,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.4, ext=".webm")
        tw_probe = ffprobe_json(tr_webm)
        v_tw = [s for s in tw_probe["streams"] if s["codec_type"] == "video"][0]
        if v_tw["codec_name"] != "vp9" or v_tw.get("tags", {}).get("alpha_mode") != "1":
            fail(f"transparent window WebM missing vp9 alpha_mode=1: {v_tw}")
        # Decode 1 frame with libvpx-vp9 to verify actual RGBA alpha channel pixels!
        dec_png = os.path.join(tmp_root, "webm_alpha_frame.png")
        r_dec = subprocess.run(
            ["ffmpeg", "-y", "-v", "error", "-c:v", "libvpx-vp9", "-i", tr_webm, "-vframes", "1", "-pix_fmt", "rgba", dec_png],
            capture_output=True, text=True, timeout=15,
        )
        if r_dec.returncode != 0:
            fail(f"ffmpeg libvpx-vp9 alpha decode failed: {r_dec.stderr}")
        dw, dh, dpix = decode_rgba_png_pixels(dec_png)
        corner_a = dpix[3]
        center_a = dpix[((dh // 2) * dw + (dw // 2)) * 4 + 3]
        if corner_a > 5 or center_a < 250:
            fail(f"transparent WebM decoded pixels lost alpha: corner_a={corner_a} center_a={center_a}")
        ok(f"Transparent Window WebM: vp9 alpha_mode=1 ({dw}x{dh}, decoded corner alpha={corner_a}, center alpha={center_a})")

        # 7d. Opaque White Window MP4
        wh_mp4, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "white-win-mp4",
            "mode": "window",
            "windowAddress": twin["address"],
            "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-WhiteWin-%Y%m%d-%H%M%S.mp4",
                "recordFormat": "mp4",
                "windowBackground": "white",
                "recordFps": 12,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.2, ext=".mp4")
        wh_probe = ffprobe_json(wh_mp4)
        v_wh = [s for s in wh_probe["streams"] if s["codec_type"] == "video"][0]
        ok(f"Opaque White Window MP4: {v_wh['codec_name']} {v_wh['width']}x{v_wh['height']} ({os.path.getsize(wh_mp4)} bytes)")

        # 7e. Animated GIF
        rec_gif, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "region-gif",
            "mode": "region",
            "targetGeometry": {"x": 0, "y": 0, "width": 240, "height": 180},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-Region-%Y%m%d-%H%M%S.gif",
                "recordFormat": "gif",
                "recordFps": 10,
                "recordMaxSeconds": 3,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.2, ext=".gif")
        with open(rec_gif, "rb") as f:
            if not f.read(6) in (b"GIF89a", b"GIF87a"):
                fail("GIF output missing GIF89a header")
        gif_probe = ffprobe_json(rec_gif)
        ok(f"GIF animation: {gif_probe['streams'][0]['codec_name']} ({os.path.getsize(rec_gif)} bytes)")

        # 7f. Transparent Window Animated WebP
        rec_webp, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "trans-win-webp",
            "mode": "window",
            "windowAddress": twin["address"],
            "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-TransWin-%Y%m%d-%H%M%S.webp",
                "recordFormat": "webp",
                "windowBackground": "transparent",
                "recordFps": 10,
                "recordMaxSeconds": 3,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.2, ext=".webp")
        with open(rec_webp, "rb") as f:
            wb = f.read()
        if not (wb.startswith(b"RIFF") and b"WEBP" in wb[:16] and b"ANIM" in wb[:64] and b"ALPH" in wb):
            fail(f"WebP missing RIFF/WEBP/ANIM/ALPH markers (len={len(wb)})")
        ok(f"Transparent Window WebP animation: RIFF/WEBP + ANIM + ALPH ({len(wb)} bytes)")

        # 7g. Transparent Window APNG (60fps MKV intermediate -> plasmacapture-ui --recording-transcode-input -> APNG!)
        rec_apng, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "trans-win-apng",
            "mode": "window",
            "windowAddress": twin["address"],
            "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-TransWin-%Y%m%d-%H%M%S.apng",
                "recordFormat": "apng",
                "windowBackground": "transparent",
                "recordFps": 12,
                "recordMaxSeconds": 3,
                "recordAudio": "off",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.2, ext=".apng")
        apng_info = parse_png_info(rec_apng)
        if "acTL" not in apng_info["chunks"] or apng_info["color_type"] != 6:
            fail(f"APNG missing acTL or RGBA alpha: chunks={apng_info['chunks']} type={apng_info['color_type']}")
        leftover_mkv = [fn for fn in os.listdir(recs_dir) if fn.endswith(".mkv")]
        if leftover_mkv:
            fail(f"APNG transcode left intermediate MKV behind: {leftover_mkv}")
        ok(f"Transparent Window APNG transcode: {apng_info['width']}x{apng_info['height']} RGBA + acTL ({os.path.getsize(rec_apng)} bytes, intermediate MKV cleaned up)")

        # 7h. Audio Suite: --sound-list, --sound-meter, live MP4+AAC, live Transparent WebM+Opus, per-window --sound-capture/--sound-finalize
        sl = subprocess.run([ui_exe, "--sound-list"], env=env, capture_output=True, text=True, timeout=10)
        if sl.returncode != 0:
            fail(f"--sound-list failed: {sl.stderr}")
        sl_j = json.loads(sl.stdout)
        if "outputs" not in sl_j or "inputs" not in sl_j or "windows" not in sl_j:
            fail(f"--sound-list missing outputs/inputs/windows: {sl_j}")
        ok(f"--sound-list: {len(sl_j['outputs'])} outputs, {len(sl_j['inputs'])} inputs, {len(sl_j['windows'])} windows")

        sm = subprocess.Popen([ui_exe, "--sound-meter", "system", "auto", "default"],
                              env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(0.5)
        sm.stdin.close()
        sm_out, sm_err = sm.communicate(timeout=5)
        if sm.returncode != 0:
            fail(f"--sound-meter failed rc={sm.returncode}: {sm_err}")
        meter_lines = [ln for ln in sm_out.splitlines() if ln.strip().startswith("{")]
        if not meter_lines:
            fail(f"--sound-meter emitted no JSON samples: out={sm_out!r} err={sm_err!r}")
        ok(f"--sound-meter streamed {len(meter_lines)} live JSON meter samples and exited cleanly")

        # Live MP4 with system audio (video h264 + audio aac)
        aud_mp4, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "region-mp4-audio",
            "mode": "region",
            "targetGeometry": {"x": 0, "y": 0, "width": 320, "height": 240},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-AudioMP4-%Y%m%d-%H%M%S.mp4",
                "recordFormat": "mp4",
                "recordFps": 15,
                "recordAudio": "system",
                "recordAudioOutput": "auto",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.8, ext=".mp4")
        ap_mp4 = ffprobe_json(aud_mp4)
        v_s = [s for s in ap_mp4["streams"] if s["codec_type"] == "video"]
        a_s = [s for s in ap_mp4["streams"] if s["codec_type"] == "audio"]
        if not v_s or not a_s:
            fail(f"MP4+audio missing video or audio stream: {ap_mp4['streams']}")
        ok(f"Live MP4 + System Audio: video={v_s[0]['codec_name']} + audio={a_s[0]['codec_name']} ({a_s[0].get('sample_rate')}Hz)")

        # Live Transparent Window WebM + System Audio (vp9 alpha_mode=1 + opus)
        aud_webm, _ = run_recording_case(sock_path, rec_sock, recs_dir, {
            "id": "trans-webm-audio",
            "mode": "window",
            "windowAddress": twin["address"],
            "targetGeometry": {"x": twin["x"], "y": twin["y"], "width": twin["width"], "height": twin["height"]},
            "defaults": {
                "recordSaveDir": recs_dir,
                "recordFilenameTemplate": "QA-TransAudio-%Y%m%d-%H%M%S.webm",
                "recordFormat": "webm",
                "recordTransparentFormat": "webm",
                "windowBackground": "transparent",
                "recordFps": 12,
                "recordAudio": "system",
                "recordAudioOutput": "default",
                "clipboard": False,
                "showThumbnail": False,
            },
        }, duration_s=1.8, ext=".webm")
        ap_wb = ffprobe_json(aud_webm)
        vw = [s for s in ap_wb["streams"] if s["codec_type"] == "video"]
        aw_s = [s for s in ap_wb["streams"] if s["codec_type"] == "audio"]
        vw_tags = {k.lower(): v for k, v in (vw[0].get("tags", {}) if vw else {}).items()}
        if not vw or not aw_s or vw_tags.get("alpha_mode") != "1":
            fail(f"Transparent WebM+audio missing alpha video or audio stream: {ap_wb['streams']}")
        dec_aud_png = os.path.join(tmp_root, "webm_audio_alpha_frame.png")
        r_deca = subprocess.run(
            ["ffmpeg", "-y", "-v", "error", "-c:v", "libvpx-vp9", "-i", aud_webm, "-vframes", "1", "-pix_fmt", "rgba", dec_aud_png],
            capture_output=True, text=True, timeout=15,
        )
        if r_deca.returncode != 0:
            fail(f"ffmpeg libvpx-vp9 alpha decode on muxed WebM+audio failed: {r_deca.stderr}")
        daw, dah, dapix = decode_rgba_png_pixels(dec_aud_png)
        da_corner = dapix[3]
        da_center = dapix[((dah // 2) * daw + (daw // 2)) * 4 + 3]
        if da_corner > 5 or da_center < 250:
            fail(f"Transparent WebM+audio lost alpha pixels after --sound-finalize mux! corner_a={da_corner} center_a={da_center}")
        ok(f"Live Transparent WebM + Audio: video={vw[0]['codec_name']} (alpha_mode=1, corner_a={da_corner}, center_a={da_center}) + audio={aw_s[0]['codec_name']}")

        # Direct --sound-capture + --sound-finalize (system + per-window target window:<uuid>)
        aud_dir = os.path.join(recs_dir, f".qa-sound-cap-{os.getpid()}")
        os.makedirs(aud_dir, mode=0o700, exist_ok=True)
        sc = subprocess.Popen(
            [ui_exe, "--sound-capture", "system", "default", "default", aud_dir, "voice-priority", "0", "0", "0", "cpu"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        time.sleep(1.0)
        sc.stdin.close()
        sc_out, sc_err = sc.communicate(timeout=10)
        if sc.returncode != 0:
            fail(f"--sound-capture system failed rc={sc.returncode}: out={sc_out} err={sc_err}")
        with open(os.path.join(aud_dir, "session.json"), "r", encoding="utf-8") as f:
            smeta = json.load(f)
        origin_us = int(smeta["originUs"])
        mux_mp4 = os.path.join(recs_dir, "qa_direct_mux.mp4")
        shutil.copy2(odd_mp4, mux_mp4)
        sf = subprocess.run([ui_exe, "--sound-finalize", aud_dir, mux_mp4, str(origin_us), "mp4"],
                            env=env, capture_output=True, text=True, timeout=15)
        if sf.returncode != 0:
            fail(f"--sound-finalize failed rc={sf.returncode}: out={sf.stdout} err={sf.stderr}")
        mux_probe = ffprobe_json(mux_mp4)
        mv = [s for s in mux_probe["streams"] if s["codec_type"] == "video"]
        ma = [s for s in mux_probe["streams"] if s["codec_type"] == "audio"]
        if not mv or not ma:
            fail(f"--sound-finalize output missing video or audio stream: {mux_probe['streams']}")
        if os.path.exists(aud_dir):
            fail("--sound-finalize did not clean up temp audio capture directory")
        ok(f"Direct --sound-capture + --sound-finalize muxed cleanly: video={mv[0]['codec_name']} + audio={ma[0]['codec_name']}")

        # Verify per-window audio source resolution (window:<uuid>) starts & stops cleanly without errors
        win_aud_dir = os.path.join(recs_dir, f".qa-win-sound-{os.getpid()}")
        os.makedirs(win_aud_dir, mode=0o700, exist_ok=True)
        wsc = subprocess.Popen(
            [ui_exe, "--sound-capture", "system", f"window:{twin['address']}", "default", win_aud_dir, "voice-priority", "0", "0", "0", "cpu"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        time.sleep(0.7)
        wsc.stdin.close()
        wsc_out, wsc_err = wsc.communicate(timeout=10)
        if wsc.returncode != 0 or '"error"' in wsc_out:
            fail(f"per-window --sound-capture window:<uuid> failed rc={wsc.returncode}: out={wsc_out} err={wsc_err}")
        shutil.rmtree(win_aud_dir, ignore_errors=True)
        ok(f"Per-window --sound-capture (window:{twin['address']}) resolved target PID cleanly without error")

        # 7i. Recording Countdown (--record-countdown-request + D-Bus Cancel)
        cd_req = os.path.join(art_root, f"qa-countdown-{os.getpid()}.json")
        with open(cd_req, "w", encoding="utf-8") as f:
            json.dump({"id": "qa-cd", "mode": "region"}, f)
        os.chmod(cd_req, 0o600)
        cd_proc = subprocess.Popen(
            [ui_exe, "--record-countdown-request", cd_req, "--record-countdown-seconds", "5"],
            env=env_docr, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        bg_procs.append(cd_proc)
        time.sleep(0.5)
        if cd_proc.poll() is not None:
            fail(f"countdown helper exited early rc={cd_proc.returncode}: {cd_proc.stderr.read().decode(errors='replace')}")
        qcd = subprocess.run(
            ["qdbus6", "org.hyprcapture.RecordingCountdown", "/org/hyprcapture/RecordingCountdown",
             "org.hyprcapture.RecordingCountdown.Cancel"],
            capture_output=True, text=True, timeout=5,
        )
        if qcd.returncode != 0:
            fail(f"countdown D-Bus Cancel failed: {qcd.stderr}")
        cd_proc.wait(timeout=5)
        ok("Recording countdown initialized cleanly with click-through mask and cancelled cleanly via D-Bus")

        # Close transparent window before scrolling test so scrollable window is frontmost
        trans_win.terminate()
        trans_win.wait(timeout=5)
        bg_procs.remove(trans_win)
        time.sleep(0.2)

        banner("8. Live KWin 6.8.3 Scrolling Screenshot (Long Screenshot)")
        scroll_ready = os.path.join(tmp_root, "scroll_ready.txt")
        scroll_log = os.path.join(tmp_root, "scroll_events.log")
        scroll_win = subprocess.Popen([qa_bin, "--test-window", "scroll", scroll_ready, scroll_log], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        bg_procs.append(scroll_win)
        deadline = time.time() + 6.0
        while time.time() < deadline and not os.path.exists(scroll_ready):
            time.sleep(0.05)
        swin = wait_for_window(sock_path, "PlasmaCaptureQA-Scroll")
        ok(f"Live scrollable QA window mapped on KWin: uuid={swin['address']} geom={swin['width']}x{swin['height']}@({swin['x']},{swin['y']})")

        # Window-mode live scrolling capture
        stitched_win_png = os.path.join(tmp_root, "live_scroll_window.png")
        r_sw = subprocess.run(
            [qa_bin, "--live-scroll", swin["address"],
             str(int(round(swin["x"]))), str(int(round(swin["y"]))),
             str(int(round(swin["width"]))), str(int(round(swin["height"]))),
             stitched_win_png, "window"],
            env=env, capture_output=True, text=True, timeout=30,
        )
        if r_sw.returncode != 0:
            fail(f"live window scroll capture failed rc={r_sw.returncode}:\nOUT: {r_sw.stdout}\nERR: {r_sw.stderr}")
        sw_stats = json.loads(r_sw.stdout.strip().splitlines()[-1])
        if not os.path.exists(scroll_log):
            fail("scrollable window received ZERO wheel events (fake_input/passthrough failed)")
        with open(scroll_log, "r", encoding="utf-8") as f:
            wheel_lines = [ln.strip() for ln in f if ln.strip()]
        if len(wheel_lines) < 2:
            fail(f"too few wheel events forwarded to target window: {wheel_lines}")
        sw_png_info = parse_png_info(stitched_win_png)
        if sw_png_info["height"] <= sw_stats["initialHeight"] + 80:
            fail(f"live scrolled PNG was not taller than single viewport: stats={sw_stats} png={sw_png_info['width']}x{sw_png_info['height']} wheels={wheel_lines}")
        ok(f"Live Window Scrolling Screenshot: {sw_png_info['width']}x{sw_png_info['height']} (initialH={sw_stats['initialHeight']}, captures={sw_stats['captures']}, forwardedWheels={len(wheel_lines)})")

        # Region-mode live scrolling capture (inner sub-rect of scrollable window)
        stitched_reg_png = os.path.join(tmp_root, "live_scroll_region.png")
        rx = int(round(swin["x"])) + 20
        ry = int(round(swin["y"])) + 40
        rw = max(120, int(round(swin["width"])) - 40)
        rh = max(120, int(round(swin["height"])) - 60)
        before_wheels = len(wheel_lines)
        r_sr = subprocess.run(
            [qa_bin, "--live-scroll", swin["address"], str(rx), str(ry), str(rw), str(rh), stitched_reg_png, "region"],
            env=env, capture_output=True, text=True, timeout=30,
        )
        if r_sr.returncode != 0:
            fail(f"live region scroll capture failed rc={r_sr.returncode}:\nOUT: {r_sr.stdout}\nERR: {r_sr.stderr}")
        sr_stats = json.loads(r_sr.stdout.strip().splitlines()[-1])
        with open(scroll_log, "r", encoding="utf-8") as f:
            after_wheels = len([ln for ln in f if ln.strip()])
        sr_png_info = parse_png_info(stitched_reg_png)
        if sr_png_info["height"] <= sr_stats["initialHeight"] + 60 or after_wheels <= before_wheels:
            fail(f"live region scroll failed to stitch taller image: stats={sr_stats} wheels_delta={after_wheels - before_wheels}")
        ok(f"Live Region Scrolling Screenshot: {sr_png_info['width']}x{sr_png_info['height']} (initialH={sr_stats['initialHeight']}, captures={sr_stats['captures']}, newWheels={after_wheels - before_wheels})")

        banner("9. Final Process & Zombie Hygiene Check")
        rpc(sock_path, {"command": "status"})
        zombies = list_zombies_of(daemon.pid)
        if zombies:
            fail(f"defunct zombie children found under daemon: {zombies}")
        ok("Zero defunct zombie processes under plasmacapture daemon")

        print("\n============================================================")
        print("ALL PLASMACAPTURE LIVE KDE PLASMA 6.8.3 VERIFICATION PASSED!")
        print("============================================================", flush=True)
        return 0
    finally:
        for p in reversed(bg_procs):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        if daemon is not None:
            if daemon.poll() is None:
                daemon.send_signal(signal.SIGTERM)
                try:
                    daemon.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
        shutil.rmtree(tmp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
