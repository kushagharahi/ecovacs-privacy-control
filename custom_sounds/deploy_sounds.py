#!/usr/bin/env python3
"""
Custom Sound Conversion & Wipe-Safe Deployment Tool for Ecovacs OZMO 930
========================================================================
Converts MP3/WAV/M4A clips into RK3188 DAC-padded 16kHz mono Vorbis OGG files
and deploys custom_sounds/ onto the robot over Telnet (port 23).

Safe to run on a freshly wiped /data partition:
  1. Preserves all factory /media/music/EN/*.ogg prompts into /data/music/EN/
     before bind-mounting so stock voice lines are never shadowed.
  2. Uploads custom OGG files to /data/music/EN/<id>.ogg with MD5 verification.
  3. Writes /data/custom_sounds.json for ecovacs-bot & Home Assistant discovery.
  4. Installs /data/autostart/20-custom-sounds.sh and mounts /media/music/EN.
  5. Sends SIGHUP to ecovacs-bot so /sounds and Home Assistant update silently
     without playing any audio on the robot.

Usage:
  # Redeploy all configured custom sounds (e.g. after wiping /data):
  python3 custom_sounds/deploy_sounds.py --robot-ip 192.168.x.x

  # Convert & register a new audio clip, then deploy it:
  python3 custom_sounds/deploy_sounds.py \
    --add path/to/clip.mp3 \
    --name "My Custom Clip" \
    --slug my-custom-clip \
    --robot-ip 192.168.x.x

  # Convert & register locally only (no robot connection):
  python3 custom_sounds/deploy_sounds.py \
    --add path/to/clip.mp3 \
    --name "My Custom Clip" \
    --slug my-custom-clip \
    --no-deploy

  # Verify installed custom sounds on the robot without modifying anything:
  python3 custom_sounds/deploy_sounds.py --robot-ip 192.168.x.x --verify-only
"""

import argparse
import base64
import hashlib
import json
import os
import re
import socket
import subprocess
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_MANIFEST = os.path.join(SCRIPT_DIR, "sounds.json")

# Stock OZMO 930 sound IDs occupy sparse slots in 0..90.
# Custom sounds default to 99 downward (99, 98, 97, ..., 91) so two-digit "%02d"
# Home Assistant soundboard labels sort cleanly at the bottom of the dropdown,
# then overflow to 100+ if 91..99 are full.
STOCK_RESERVED_MAX = 90


def calc_md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def slugify(text):
    slug = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")
    return slug or "custom-sound"


def load_manifest(manifest_path):
    if not os.path.isfile(manifest_path):
        return {}
    with open(manifest_path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    normalized = {}
    for sid, entry in raw.items():
        if isinstance(entry, str):
            normalized[str(sid)] = {"name": entry, "file": f"{sid}.ogg"}
        else:
            normalized[str(sid)] = {
                "name": entry["name"],
                "file": entry["file"],
            }
    return normalized


def save_manifest(manifest_path, manifest):
    ordered = {
        k: manifest[k]
        for k in sorted(manifest.keys(), key=lambda x: int(x))
    }
    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(ordered, f, indent=2, ensure_ascii=False)
        f.write("\n")


def pick_sound_id(manifest, slug):
    for sid, entry in manifest.items():
        if entry.get("file") == f"{slug}.ogg":
            return sid
    used = {int(k) for k in manifest.keys()}
    for candidate in range(99, STOCK_RESERVED_MAX, -1):
        if candidate not in used:
            return str(candidate)
    candidate = 100
    while candidate in used:
        candidate += 1
    return str(candidate)


def probe_audio_stream(path):
    """Return (codec_name, sample_rate, channels) using ffprobe, or (None, None, None)."""
    cmd = [
        "ffprobe",
        "-v",
        "error",
        "-select_streams",
        "a:0",
        "-show_entries",
        "stream=codec_name,sample_rate,channels",
        "-of",
        "json",
        path,
    ]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            return None, None, None
        data = json.loads(res.stdout)
        streams = data.get("streams", [])
        if not streams:
            return None, None, None
        s = streams[0]
        return s.get("codec_name"), int(s.get("sample_rate", 0)), int(s.get("channels", 0))
    except Exception:
        return None, None, None


def measure_volume_db(path):
    """Return (mean_db, max_db) via ffmpeg volumedetect, or (None, None)."""
    cmd = ["ffmpeg", "-hide_banner", "-i", path, "-af", "volumedetect", "-f", "null", "-"]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True)
        mean_m = re.search(r"mean_volume:\s*([-\d.]+)\s*dB", res.stderr)
        max_m = re.search(r"max_volume:\s*([-\d.]+)\s*dB", res.stderr)
        if mean_m and max_m:
            return float(mean_m.group(1)), float(max_m.group(1))
    except Exception:
        pass
    return None, None


def compute_auto_gain_db(input_path, target_mean_db=-11.0, target_peak_db=-0.2, max_boost_db=20.0):
    """
    Compute clean makeup gain (dB) for quiet clips without single-pass loudnorm
    pumping on short soundboard effects. Paired with alimiter to prevent clipping.
    """
    mean_db, max_db = measure_volume_db(input_path)
    if mean_db is None or max_db is None:
        return 0.0
    peak_gain = max(0.0, target_peak_db - max_db)
    mean_gain = max(0.0, target_mean_db - mean_db)
    gain = max(peak_gain, min(mean_gain, peak_gain + 4.0))
    return round(min(gain, max_boost_db), 1)


def convert_audio_to_ogg(input_path, output_path, delay_ms=350, normalize=True):
    """
    Convert input audio to 16kHz mono Vorbis OGG with automatic loudness boost
    (for quiet clips) and 350ms lead-in padding for RK3188 DAC wake-up latency.
    Safe when input_path == output_path (writes via temporary file).
    """
    tmp_out = output_path + ".converting.ogg"
    filters = []
    gain_db = compute_auto_gain_db(input_path) if normalize else 0.0
    if gain_db >= 1.0:
        filters.append(f"volume={gain_db:.1f}dB")
        filters.append("alimiter=limit=0.97:attack=5:release=50:level=disabled")
    if delay_ms > 0:
        filters.append(f"adelay={delay_ms}:all=1")
    af_chain = ",".join(filters) if filters else "anull"

    cmd = [
        "ffmpeg",
        "-y",
        "-hide_banner",
        "-loglevel",
        "error",
        "-i",
        input_path,
        "-af",
        af_chain,
        "-ar",
        "16000",
        "-ac",
        "1",
        "-c:a",
        "libvorbis",
        tmp_out,
    ]
    gain_note = f", +{gain_db:.1f}dB boost" if gain_db >= 1.0 else ""
    pad_note = f", +{delay_ms}ms pad" if delay_ms > 0 else ""
    print(f"[CONVERT] {os.path.basename(input_path)} -> {os.path.basename(output_path)} (16kHz mono Vorbis OGG{gain_note}{pad_note})")
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
        print(f"[ERROR] ffmpeg failed:\n{res.stderr}")
        sys.exit(1)
    os.replace(tmp_out, output_path)
    size_kb = os.path.getsize(output_path) / 1024.0
    print(f"[CONVERT] Wrote {output_path} ({size_kb:.1f} KiB, MD5 {calc_md5(output_path)})")


def auto_discover_new_files(sounds_dir, manifest, delay_ms=350):
    """
    Automatically ingest any unregistered .ogg/.mp3/.wav/.m4a/.aac/.flac/.opus
    files dropped into custom_sounds/, transcoding to 16kHz mono Vorbis OGG (+350ms pad)
    and registering them in sounds.json.
    """
    registered_files = {entry["file"] for entry in manifest.values()}
    audio_exts = {".ogg", ".mp3", ".wav", ".m4a", ".aac", ".flac", ".opus", ".webm"}
    changed = False

    for fname in sorted(os.listdir(sounds_dir)):
        if fname.startswith(".") or fname.endswith(".converting.ogg"):
            continue
        stem, ext = os.path.splitext(fname)
        ext_lower = ext.lower()
        if ext_lower not in audio_exts:
            continue

        slug = slugify(stem)
        target_ogg_name = f"{slug}.ogg"
        src_path = os.path.join(sounds_dir, fname)
        dst_path = os.path.join(sounds_dir, target_ogg_name)

        if fname in registered_files or target_ogg_name in registered_files:
            # Still verify existing .ogg is 16kHz mono Vorbis (e.g. if overwritten with raw Opus OGG)
            if os.path.isfile(dst_path):
                codec, rate, ch = probe_audio_stream(dst_path)
                if codec and (codec != "vorbis" or rate != 16000 or ch != 1):
                    print(f"[FIX-FORMAT] {target_ogg_name} is {codec}/{rate}Hz/{ch}ch; transcoding to 16kHz mono Vorbis...")
                    convert_audio_to_ogg(dst_path, dst_path, delay_ms=delay_ms)
            continue

        codec, rate, ch = probe_audio_stream(src_path)
        needs_convert = (ext_lower != ".ogg") or (codec is not None and (codec != "vorbis" or rate != 16000 or ch != 1))
        if needs_convert:
            convert_audio_to_ogg(src_path, dst_path, delay_ms=delay_ms)
            if os.path.abspath(src_path) != os.path.abspath(dst_path) and os.path.exists(src_path):
                os.remove(src_path)
        elif os.path.abspath(src_path) != os.path.abspath(dst_path):
            os.replace(src_path, dst_path)

        display_name = stem.replace("-", " ").replace("_", " ").strip().capitalize()
        sid = pick_sound_id(manifest, slug)
        manifest[sid] = {
            "name": display_name,
            "file": target_ogg_name,
        }
        registered_files.add(target_ogg_name)
        changed = True
        print(f"[AUTO-ADD] Registered SID {sid}: '{display_name}' ({target_ogg_name})")

    return changed


def generate_autostart_hook():
    return """#!/bin/sh
case "$1" in
  stop)
    umount /media/music/EN 2>/dev/null
    ;;
  *)
    if [ -d /data/music/EN ]; then
      if ! mount | grep -q '/media/music/EN'; then
        mount --bind /data/music/EN /media/music/EN
      fi
    fi
    ;;
esac
"""


class TelnetSession:
    def __init__(self, host, port=23, timeout=6):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.sock = None

    def connect(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.settimeout(self.timeout)
        self.sock.connect((self.host, self.port))
        time.sleep(0.3)
        self.read_available()

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None

    def read_available(self, wait_secs=0.35):
        self.sock.settimeout(wait_secs)
        buffer = b""
        start = time.time()
        while time.time() - start < wait_secs:
            try:
                data = self.sock.recv(8192)
                if not data:
                    break
                buffer += data
            except socket.timeout:
                break
            except Exception:
                break
        return buffer.decode("utf-8", errors="ignore")

    def run_cmd(self, cmd, wait_secs=0.5):
        self.read_available(wait_secs=0.05)
        self.sock.sendall((cmd.strip() + "\r\n").encode("utf-8"))
        time.sleep(wait_secs)
        return self.read_available(wait_secs=wait_secs)

    def send_file_b64(self, local_path, remote_path, expected_md5):
        """
        Pure Telnet port-23 transfer using chunked base64 into /tmp RAM first,
        verifying MD5 before moving onto the 7.7 MiB /data partition.
        Requires zero extra TCP ports.
        """
        with open(local_path, "rb") as f:
            b64_data = base64.b64encode(f.read()).decode("ascii")

        tmp_b64 = f"/tmp/snd_{os.path.basename(remote_path)}.b64"
        tmp_bin = f"/tmp/snd_{os.path.basename(remote_path)}.tmp"
        self.run_cmd(f"rm -f {tmp_b64} {tmp_bin}", wait_secs=0.2)

        chunk_size = 768
        for i in range(0, len(b64_data), chunk_size):
            chunk = b64_data[i : i + chunk_size]
            op = ">" if i == 0 else ">>"
            self.sock.sendall(f"printf '%s' '{chunk}' {op} {tmp_b64}\r\n".encode("utf-8"))
            time.sleep(0.06)
            self.read_available(wait_secs=0.04)

        self.run_cmd(f"base64 -d {tmp_b64} > {tmp_bin} && rm -f {tmp_b64}", wait_secs=0.5)
        md5_out = self.run_cmd(f"md5sum {tmp_bin}", wait_secs=0.4)
        if expected_md5 not in md5_out:
            self.run_cmd(f"rm -f {tmp_bin}", wait_secs=0.2)
            raise RuntimeError(f"MD5 mismatch staging {remote_path}: expected {expected_md5}, got {md5_out.strip()}")

        self.run_cmd(f"mv {tmp_bin} {remote_path} && chmod 644 {remote_path}", wait_secs=0.4)


def verify_robot(session, manifest, sounds_dir):
    print("\n--- Custom Sounds Status on Robot ---")
    print(session.run_cmd("df -h /data; mount | grep '/media/music/EN' || echo 'WARN: /media/music/EN NOT bind-mounted'", wait_secs=0.6).strip())
    print("\n[/data/custom_sounds.json]:")
    print(session.run_cmd("cat /data/custom_sounds.json 2>/dev/null || echo '(missing)'", wait_secs=0.4).strip())
    print("\n[MD5 Verification]:")
    all_ok = True
    for sid in sorted(manifest.keys(), key=lambda x: int(x)):
        entry = manifest[sid]
        local_path = os.path.join(sounds_dir, entry["file"])
        remote_path = f"/data/music/EN/{sid}.ogg"
        if not os.path.isfile(local_path):
            print(f"  [MISSING LOCAL] {sid} ({entry['name']}): {local_path}")
            all_ok = False
            continue
        expected = calc_md5(local_path)
        out = session.run_cmd(f"md5sum /media/music/EN/{sid}.ogg {remote_path} 2>/dev/null", wait_secs=0.4)
        matches = out.count(expected)
        status = "OK (data + mounted /media)" if matches >= 2 else ("PARTIAL" if matches == 1 else "MISSING/MISMATCH")
        if matches < 2:
            all_ok = False
        print(f"  SID {sid:>3} | {entry['name']:<24} | {entry['file']:<24} | {status}")

    print("\n[Controller /sounds Custom Entries]:")
    api_out = session.run_cmd("wget -q -O - http://127.0.0.1:8000/sounds 2>/dev/null || echo '{}'", wait_secs=0.6)
    for sid in sorted(manifest.keys(), key=lambda x: int(x)):
        present = f'"{sid}":' in api_out
        print(f"  SID {sid:>3} registered in :8000/sounds -> {'YES' if present else 'NO'}")
    return all_ok


def main():
    parser = argparse.ArgumentParser(description="Convert and deploy custom OZMO 930 sounds over Telnet")
    parser.add_argument("--manifest", default=DEFAULT_MANIFEST, help="Path to sounds.json manifest")
    parser.add_argument("--add", metavar="AUDIO_FILE", help="Convert MP3/WAV/M4A file and add to custom_sounds/")
    parser.add_argument("--name", help="Display name in Home Assistant for --add (e.g. 'My Custom Clip')")
    parser.add_argument("--slug", help="Output filename stem in custom_sounds/ (e.g. 'my-custom-clip')")
    parser.add_argument("--id", dest="sound_id", type=int, help="Explicit numeric sound ID (>90 recommended)")
    parser.add_argument("--delay-ms", type=int, default=350, help="Lead-in silence padding in ms for DAC wake-up (default: 350)")
    parser.add_argument("--no-deploy", action="store_true", help="Only convert and update local manifest; skip robot deployment")
    parser.add_argument("--robot-ip", default=os.getenv("ROBOT_IP"), help="Robot IP address")
    parser.add_argument("--port", type=int, default=23, help="Robot Telnet port (default: 23)")
    parser.add_argument("--verify-only", action="store_true", help="Verify robot state without modifying files")
    args = parser.parse_args()

    sounds_dir = os.path.dirname(os.path.abspath(args.manifest))
    manifest = load_manifest(args.manifest)

    if args.add:
        if not os.path.isfile(args.add):
            print(f"[ERROR] Input audio file not found: {args.add}")
            sys.exit(1)
        slug = args.slug or slugify(args.name or os.path.splitext(os.path.basename(args.add))[0])
        if slug.endswith(".ogg"):
            slug = slug[:-4]
        display_name = args.name or slug.replace("-", " ").capitalize()
        sid = str(args.sound_id) if args.sound_id is not None else pick_sound_id(manifest, slug)

        out_ogg = os.path.join(sounds_dir, f"{slug}.ogg")
        convert_audio_to_ogg(args.add, out_ogg, delay_ms=args.delay_ms)

        manifest[sid] = {
            "name": display_name,
            "file": f"{slug}.ogg",
        }
        save_manifest(args.manifest, manifest)
        print(f"[MANIFEST] Registered SID {sid}: '{display_name}' ({slug}.ogg) in {os.path.basename(args.manifest)}")

    if auto_discover_new_files(sounds_dir, manifest, delay_ms=args.delay_ms):
        save_manifest(args.manifest, manifest)

    if args.no_deploy:
        return

    if not args.robot_ip:
        print("[ERROR] Provide --robot-ip <ROBOT_IP> (or pass --no-deploy for local conversion only).")
        sys.exit(1)

    if not manifest:
        print(f"[ERROR] Manifest {args.manifest} has no sounds configured.")
        sys.exit(1)

    for sid, entry in manifest.items():
        local_ogg = os.path.join(sounds_dir, entry["file"])
        if not os.path.isfile(local_ogg):
            print(f"[ERROR] Missing local OGG file for SID {sid}: {local_ogg}")
            sys.exit(1)

    print(f"[CONNECT] Connecting to {args.robot_ip}:{args.port}...")
    session = TelnetSession(args.robot_ip, port=args.port)
    session.connect()
    print("[CONNECTED] Root shell acquired.")

    try:
        if args.verify_only:
            ok = verify_robot(session, manifest, sounds_dir)
            sys.exit(0 if ok else 1)

        # 1. Seed /data/music/EN with stock /media/music/EN/*.ogg safely (wipe-safe).
        print("[INIT] Ensuring /data/music/EN contains stock voice prompts...")
        seed_cmd = (
            "mkdir -p /data/music/EN /data/autostart; "
            "if [ ! -f /data/music/EN/0.ogg ]; then "
            "  if mount | grep -q '/media/music/EN'; then umount /media/music/EN 2>/dev/null; fi; "
            "  for f in /media/music/EN/*.ogg; do "
            "    [ -f \"$f\" ] && cp -p \"$f\" /data/music/EN/; "
            "  done; "
            "fi"
        )
        session.run_cmd(seed_cmd, wait_secs=1.2)

        # 2. Upload each custom .ogg to /data/music/EN/<sid>.ogg
        for sid in sorted(manifest.keys(), key=lambda x: int(x)):
            entry = manifest[sid]
            local_ogg = os.path.join(sounds_dir, entry["file"])
            remote_ogg = f"/data/music/EN/{sid}.ogg"
            expected_md5 = calc_md5(local_ogg)

            existing = session.run_cmd(f"md5sum {remote_ogg} 2>/dev/null", wait_secs=0.3)
            if expected_md5 in existing:
                print(f"[SKIP] SID {sid} ({entry['file']}) already up-to-date on robot ({expected_md5}).")
                continue

            print(f"[UPLOAD] SID {sid}: {entry['file']} -> {remote_ogg} (MD5 {expected_md5})...")
            session.send_file_b64(local_ogg, remote_ogg, expected_md5)

        # 3. Write /data/custom_sounds.json for ecovacs-bot & Home Assistant discovery
        bot_map = {
            sid: manifest[sid]["name"]
            for sid in sorted(manifest.keys(), key=lambda x: int(x))
        }
        bot_json = json.dumps(bot_map, indent=2, ensure_ascii=False)
        print("[CONFIG] Writing /data/custom_sounds.json...")
        session.run_cmd(f"cat << 'EOF_SOUNDS' > /data/custom_sounds.json\n{bot_json}\nEOF_SOUNDS", wait_secs=0.4)

        # 4. Install /data/autostart/20-custom-sounds.sh and bind-mount /media/music/EN
        print("[MOUNT] Installing /data/autostart/20-custom-sounds.sh and mounting /media/music/EN...")
        hook_sh = generate_autostart_hook()
        session.run_cmd(f"cat << 'EOF_HOOK' > /data/autostart/20-custom-sounds.sh\n{hook_sh}EOF_HOOK", wait_secs=0.4)
        session.run_cmd("chmod 755 /data/autostart/20-custom-sounds.sh && /data/autostart/20-custom-sounds.sh start", wait_secs=0.6)

        # 5. Silently reload ecovacs-bot via SIGHUP so /sounds and Home Assistant discovery refresh immediately
        print("[RELOAD] Sending SIGHUP to ecovacs-bot to refresh /sounds & Home Assistant Soundboard...")
        session.run_cmd(
            "if [ -f /tmp/ecovacs-bot.pid ]; then kill -HUP $(cat /tmp/ecovacs-bot.pid) 2>/dev/null; "
            "else killall -HUP ecovacs-bot 2>/dev/null; fi",
            wait_secs=1.8,
        )

        verify_robot(session, manifest, sounds_dir)
    finally:
        session.close()


if __name__ == "__main__":
    main()
