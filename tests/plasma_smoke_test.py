#!/usr/bin/env python3
"""End-to-end live smoke test for PlasmaCapture on KDE Plasma 6 Wayland."""

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time


def rpc(sock_path: str, obj: dict, timeout: float = 15.0) -> dict:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    s.sendall((json.dumps(obj) + "\n").encode())
    data = b""
    while not data.endswith(b"\n"):
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    s.close()
    return json.loads(data.decode())


def main() -> int:
    build_dir = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "build")
    exe = os.path.join(build_dir, "plasmacapture")
    ui_exe = os.path.join(build_dir, "plasmacapture-ui")
    shot_exe = os.path.join(build_dir, "plasmacapture-shot")
    ocr_exe = os.path.join(build_dir, "plasmacapture-ocr")

    for path in (exe, ui_exe, shot_exe, ocr_exe):
        assert os.path.isfile(path) and os.access(path, os.X_OK), f"missing executable: {path}"
    print("[PASS] All executables built:", [os.path.basename(p) for p in (exe, ui_exe, shot_exe, ocr_exe)])

    # Check CLI help flags
    for path, arg in ((exe, "--help"), (ocr_exe, "--help"), (ui_exe, "--help")):
        r = subprocess.run([path, arg], capture_output=True, text=True, timeout=5)
        assert r.returncode == 0, f"{path} {arg} failed: {r.stderr}"
    print("[PASS] CLI --help checks passed")

    # Start daemon isolated with clean output dirs via XDG_CONFIG_HOME
    tmp_root = tempfile.mkdtemp(prefix="plasmacapture-test-")
    tmp_cfg = os.path.join(tmp_root, "config")
    tmp_shots = os.path.join(tmp_root, "shots")
    tmp_recs = os.path.join(tmp_root, "recs")
    os.makedirs(os.path.join(tmp_cfg, "plasmacapture"), mode=0o700, exist_ok=True)
    os.makedirs(tmp_shots, mode=0o700, exist_ok=True)
    os.makedirs(tmp_recs, mode=0o700, exist_ok=True)

    with open(os.path.join(tmp_cfg, "plasmacapture", "config.ini"), "w") as f:
        f.write(
            f"[General]\n"
            f"save = true\n"
            f"clipboard = false\n"
            f"show_thumbnail = false\n"
            f"screenshot_notification = false\n"
            f"allow_quick = true\n"
            f"save_dir = {tmp_shots}\n"
            f"record_save_dir = {tmp_recs}\n"
            f"record_format = mp4\n"
            f"record_fps = 15\n"
            f"record_audio = off\n"
        )

    env = os.environ.copy()
    env["XDG_CONFIG_HOME"] = tmp_cfg
    env["PLASMACAPTURE_HELPER"] = ui_exe

    daemon = subprocess.Popen([exe, "daemon"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        runtime_dir = os.path.join(env.get("XDG_RUNTIME_DIR", f"/dev/shm/plasmacapture-{os.geteuid()}"), "plasmacapture")
        sock_path = os.path.join(runtime_dir, "control.sock")
        deadline = time.time() + 5.0
        ready = False
        while time.time() < deadline:
            try:
                if os.path.exists(sock_path) and rpc(sock_path, {"command": "ping"}, timeout=0.5).get("ok"):
                    ready = True
                    break
            except OSError:
                pass
            time.sleep(0.05)
        assert ready, f"daemon control.sock did not become ready (stderr={daemon.stderr.read().decode(errors='replace') if daemon.poll() is not None else ''})"

        # 1. Status check
        st = rpc(sock_path, {"command": "status"})
        assert st.get("ok") is True and st.get("monitors", 0) >= 1, f"bad status: {st}"
        print(f"[PASS] Daemon status: monitors={st['monitors']}, windows={st['windows']}, locked={st['locked']}")

        # 2. Lock socket check
        lock_sock = os.path.join(runtime_dir, "lock.sock")
        ls = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        ls.connect(lock_sock)
        handshake = ls.recv(64).decode()
        ls.close()
        assert handshake.startswith("unlocked:"), f"unexpected lock handshake: {handshake}"
        print(f"[PASS] SessionLockServer handshake: {handshake}")

        # 3. Window list + Audio helper --sound-list check
        wl = rpc(sock_path, {"command": "list_windows"})
        assert wl.get("ok") is True, f"list_windows failed: {wl}"
        wins = wl.get("windows", [])
        print(f"[PASS] Wayland plasma-window-management: {len(wins)} window(s)")

        sound_list = subprocess.run([ui_exe, "--sound-list"], env=env, capture_output=True, text=True, timeout=10)
        assert sound_list.returncode == 0, f"--sound-list failed: {sound_list.stderr}"
        sound_json = json.loads(sound_list.stdout)
        assert "outputs" in sound_json and "inputs" in sound_json, f"bad sound-list: {sound_json}"
        print(f"[PASS] Audio helper --sound-list: {len(sound_json['outputs'])} outputs, {len(sound_json['inputs'])} inputs")

        # 4. ScreenShot2 CaptureWindow test (if a window is open)
        if wins:
            art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
            os.makedirs(art_root, mode=0o700, exist_ok=True)
            req_path = os.path.join(art_root, f"smoke-win-{os.getpid()}.json")
            with open(req_path, "w") as f:
                json.dump({
                    "id": "smoke-win",
                    "mode": "window",
                    "windowAddress": wins[0]["address"],
                    "targetGeometry": {"x": 0, "y": 0, "width": 640, "height": 480},
                    "defaults": {"windowBorder": "keep", "windowShadow": "keep", "windowBackground": "transparent"},
                }, f)
            os.chmod(req_path, 0o600)
            wr = rpc(sock_path, {"command": "window_capture", "path": req_path})
            assert wr.get("ok") is True, f"window_capture failed: {wr}"
            with open(req_path) as f:
                wresp = json.load(f)
            winfo = wresp["windows"][0]
            art_path = winfo["artifactPath"]
            w_px, h_px = winfo["artifactWidth"], winfo["artifactHeight"]
            assert os.path.getsize(art_path) == w_px * h_px * 4
            print(f"[PASS] KWin ScreenShot2 CaptureWindow: {w_px}x{h_px} RGBA ({wins[0]['class']})")
            os.remove(art_path)
            try:
                os.rmdir(os.path.dirname(art_path))
            except OSError:
                pass
            if os.path.exists(req_path):
                os.remove(req_path)

        # 5. End-to-end quick fullscreen screenshot (ScreenShot2 -> SessionStartupChannel -> plasmacapture-ui -> PNG!)
        qr = rpc(sock_path, {"command": "quick", "mode": "fullscreen"})
        assert qr.get("ok") is True, f"quick fullscreen failed: {qr}"
        saved_png = None
        for _ in range(80):
            pngs = [f for f in os.listdir(tmp_shots) if f.endswith(".png")]
            if pngs:
                candidate = os.path.join(tmp_shots, pngs[0])
                if os.path.getsize(candidate) > 100:
                    saved_png = candidate
                    break
            time.sleep(0.1)
        assert saved_png is not None, "quick fullscreen screenshot did not produce PNG"
        with open(saved_png, "rb") as f:
            sig = f.read(8)
        assert sig == b"\x89PNG\r\n\x1a\n", "invalid PNG signature"
        print(f"[PASS] End-to-end quick fullscreen screenshot: {os.path.basename(saved_png)} ({os.path.getsize(saved_png)} bytes)")

        # 6. End-to-end 1.5s KWin PipeWire screen recording (zkde_screencast_unstable_v1 -> PipeWire -> FFmpeg -> MP4!)
        art_root = f"/dev/shm/hyprcapture-{os.geteuid()}"
        os.makedirs(art_root, mode=0o700, exist_ok=True)
        rec_req = os.path.join(art_root, f"smoke-rec-{os.getpid()}.json")
        with open(rec_req, "w") as f:
            json.dump({
                "id": "smoke-rec",
                "mode": "region",
                "targetGeometry": {"x": 0, "y": 0, "width": 320, "height": 240},
                "defaults": {
                    "recordSaveDir": tmp_recs,
                    "recordFilenameTemplate": "Smoke-%Y-%m-%d-%H%M%S.mp4",
                    "recordFormat": "mp4",
                    "recordFps": 15,
                    "recordAudio": "off",
                    "clipboard": False,
                    "showThumbnail": False,
                },
            }, f)
        os.chmod(rec_req, 0o600)
        rr = rpc(sock_path, {"command": "record_start", "path": rec_req})
        assert rr.get("ok") is True, f"record_start failed: {rr}"
        time.sleep(1.5)
        sr = rpc(sock_path, {"command": "record_stop"})
        assert sr.get("ok") is True, f"record_stop failed: {sr}"

        saved_mp4 = None
        for _ in range(100):
            st2 = rpc(sock_path, {"command": "status"})
            phase = st2.get("recording", {}).get("phase", "")
            mp4s = [f for f in os.listdir(tmp_recs) if f.endswith(".mp4")]
            if phase == "inactive" and mp4s:
                candidate = os.path.join(tmp_recs, mp4s[0])
                if os.path.getsize(candidate) > 500:
                    saved_mp4 = candidate
                    break
            time.sleep(0.1)
        assert saved_mp4 is not None, "PipeWire recording did not produce valid MP4"
        probe = subprocess.run(
            ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
             "stream=codec_name,width,height", "-of", "json", saved_mp4],
            capture_output=True, text=True, timeout=10,
        )
        assert probe.returncode == 0, f"ffprobe failed: {probe.stderr}"
        info = json.loads(probe.stdout)["streams"][0]
        print(f"[PASS] End-to-end KWin PipeWire recording: {os.path.basename(saved_mp4)} ({os.path.getsize(saved_mp4)} bytes, {info})")

        print("\nALL LIVE PLASMA 6 SMOKE TESTS PASSED!")
        return 0
    finally:
        daemon.send_signal(signal.SIGTERM)
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
        shutil.rmtree(tmp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
