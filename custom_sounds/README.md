# Custom Sounds & Wipe-Safe Redeployment (OZMO 930)

This directory holds the wipe-safe Telnet deployment script (`deploy_sounds.py`) and an example manifest (`sounds.example.json`). Your actual custom audio clips (`*.ogg`, `*.mp3`, `*.wav`) and local manifest (`sounds.json`) are gitignored so personal audio files stay out of version control.

---

## 1. How Custom Audio Works on the OZMO 930

1. **Firmware Playback (`plug_audio.so`)**:
   - When the robot receives `<ctl td="PlaySound" sid="<ID>"/>` (via the Home Assistant **Voice Prompt Soundboard** entity or `POST :8000/playSound?sid=<ID>`), `medusa` invokes `AUDIO_FILE_PATH=/media/music/EN/<ID>` using `atoi(sid)`.
   - Stock English prompts (`0.ogg`..`90.ogg`) live on the read-only SquashFS root filesystem at `/media/music/EN/`.
2. **Writable Overlay (`/data/music/EN` -> `/media/music/EN`)**:
   - All stock `/media/music/EN/*.ogg` files are copied once onto the writable ext4 partition at `/data/music/EN/` alongside custom prompts (`97.ogg`, `98.ogg`, `99.ogg`, etc.).
   - `/data/autostart/20-custom-sounds.sh` runs automatically on every boot (`mount --bind /data/music/EN /media/music/EN`) so `medusa` transparently serves both stock and custom IDs without modifying SquashFS.
3. **Dynamic Controller & Home Assistant Discovery (`/data/custom_sounds.json`)**:
   - On startup (and on `SIGHUP`), `ecovacs-bot` (`pkg/ecovacs/types.go`) loads `/data/custom_sounds.json` and publishes all stock + custom options to Home Assistant MQTT Auto-Discovery (`select.ecovacs_deebot_ozmo_930_voice_prompt_soundboard` and `GET :8000/sounds`).
   - Sending `SIGHUP` to `ecovacs-bot` refreshes `/sounds` and Home Assistant's dropdown in-place with **zero sound played** and without restarting `medusa` or Home Assistant (refresh browser with `Cmd+Shift+R` / `F5` if the HA UI caches dropdown options).
4. **RK3188 Audio DAC Wake-Up Padding (Mandatory)**:
   - The Rockchip RK3188 audio DAC has a ~150–250ms power-gate wake-up delay.
   - Every custom clip **must** be encoded as **16 kHz mono Vorbis OGG** with **350 ms of lead-in silence** (`-af "adelay=350:all=1"`) so the opening syllable is never clipped.
   - Keep clips concise (~10–40 KiB each): `/data` is a `7.7 MiB` ext4 partition shared with maps, `ecovacs-bot.gz`, and `LD_PRELOAD` patches.

---

## 2. Redeploying Everything After Wiping `/data`

If you ever factory-wipe or reformat `/data` on the robot (after re-rooting and deploying `ecovacs-bot`), restore **all** custom sounds, stock sound copies, boot bind-mount hook, and Home Assistant soundboard metadata in a single command:

```bash
python3 custom_sounds/deploy_sounds.py --robot-ip <ROBOT_IP>
```

What `deploy_sounds.py` does automatically (100% silent — never triggers audio playback):
1. Checks `/data/music/EN/0.ogg`; if missing (freshly wiped `/data`), copies all stock `/media/music/EN/*.ogg` files into `/data/music/EN/` *before* bind-mounting so stock prompts are never hidden.
2. Streams every `.ogg` listed in `custom_sounds/sounds.json` over Telnet (`port 23` via `/tmp` RAM staging + `base64 -d`, requiring no extra open TCP ports) to `/data/music/EN/<sid>.ogg` and verifies `md5sum`.
3. Generates `/data/custom_sounds.json` from `custom_sounds/sounds.json`.
4. Installs `/data/autostart/20-custom-sounds.sh` (`chmod 755`) and mounts `/data/music/EN` over `/media/music/EN`.
5. Sends `SIGHUP` to `ecovacs-bot` so `:8000/sounds` and Home Assistant MQTT Discovery immediately pick up all custom prompts.

To verify the robot's installed sounds without changing any files:

```bash
python3 custom_sounds/deploy_sounds.py --robot-ip <ROBOT_IP> --verify-only
```

---

## 3. Adding a New Custom Sound

> **Drop-in Shortcut**: You can also simply drop any `.mp3`, `.wav`, `.m4a`, or `.ogg` file directly into `custom_sounds/` and run `python3 custom_sounds/deploy_sounds.py --robot-ip <ROBOT_IP>` — unregistered files (and non-Vorbis `.ogg` clips like Opus) are automatically transcoded to 16 kHz mono Vorbis with 350 ms padding, added to `custom_sounds/sounds.json`, and deployed.

### Option A: Explicit `--add` (Custom Display Name / Slug / ID)

Requires `ffmpeg` with `libvorbis` installed locally:

```bash
python3 custom_sounds/deploy_sounds.py \
  --add path/to/source.mp3 \
  --name "My Custom Clip" \
  --slug my-custom-clip \
  --robot-ip <ROBOT_IP>
```

- Automatically encodes `custom_sounds/my-custom-clip.ogg` (`16000 Hz`, mono, `libvorbis`, `350 ms` lead-in delay).
- Assigns the next unused custom sound ID (`99`, `98`, `97`, … down to `91` so two-digit `%02d` Home Assistant labels sort cleanly at the bottom of the dropdown, or `100+` once `91..99` are full; override with `--id <NUM>`).
- Updates `custom_sounds/sounds.json` and deploys to the robot.
- Pass `--no-deploy` if you want to convert and register locally without connecting to the robot yet.

### Option B: Manual `ffmpeg` Conversion + `sounds.json`

1. Convert your source audio with the 350ms DAC wake-up delay:
   ```bash
   ffmpeg -i input.mp3 -af "adelay=350:all=1" -ar 16000 -ac 1 -c:a libvorbis custom_sounds/my-clip.ogg
   ```
2. Add an entry to `custom_sounds/sounds.json` (use IDs `> 90` to avoid colliding with stock prompts `0..90`):
   ```json
   {
     "97": {
       "name": "My Clip",
       "file": "my-clip.ogg"
     }
   }
   ```
3. Run `python3 custom_sounds/deploy_sounds.py --robot-ip <ROBOT_IP>`.
