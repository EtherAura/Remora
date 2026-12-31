# Privacy Policy

*Last updated: 31 December 2026*

This privacy policy explains what data Remora accesses, stores, and transmits across the Remora
desktop application (`remora`, `remora-gui`), the host agent (`remora-host-agent`), the managed
Linux guest on Windows, the in-image Android mirror agent, and the optional companion Android apps
(Remora Phone and Remora Appearance).

**Summary:** Remora is local-first open-source software. EtherAura does not collect telemetry,
usage analytics, crash reports, or personal data from Remora, and operates no account service,
cloud backend, or relay server for it. Data stays on the computers and devices you configure unless
you explicitly enable a feature that contacts a third-party service or manually share a file.

---

## 1. Data and credentials accessed or retained

### Configuration and profile state

Remora stores your profiles, deployment entries, image sources, and runtime preferences in a local
INI file:

- **Linux and FreeBSD:** `~/.config/remorarc` (`$XDG_CONFIG_HOME/remorarc`)
- **Windows:** `%LOCALAPPDATA%\remora\remorarc`

This file can contain profile names, remote SSH target strings (`user@host`), container names,
local or remote data directory paths, display/GPU/input/network/DNS/proxy settings, shared folder
paths, configured image source URLs, per-app window mode preferences, arm64 app pins, and the
accepted version tag for optional Google Play terms (`play_terms`). Remora does **not** store SSH
passwords or key passphrases in `remorarc`.

### Remote Linux host SSH credentials

When you configure a `remote` target (`ssh_host=user@host`), Remora invokes your system OpenSSH
client (`ssh` and `scp`) using your existing SSH configuration, keys, and `ssh-agent`. Remora does
not copy, extract, or retain your personal SSH private keys or passphrases.

### Managed Linux guest state and keys (Windows)

On Windows, Remora manages a local Alpine Linux guest under QEMU on the Windows Hypervisor Platform
and stores its state in `%LOCALAPPDATA%\remora\guest\`:

- **Dedicated guest SSH keys (`client`, `client.pub`, `ssh_host_ed25519_key`,
  `ssh_host_ed25519_key.pub`, `known_hosts`):** Generated locally on first start with `ssh-keygen`
  (Ed25519) solely to authenticate Remora's loopback SSH connection to its own local guest.
- **Guest disks:** `system-overlay.qcow2` (an ephemeral layer over the shipped guest system image)
  and `data.qcow2` (a sparse virtual disk holding Docker images, containers, and each Android
  profile's `/data`, including any apps, accounts, and files you place inside Android).
- **Operational state and logs:** `state.json` (PID, accelerator, loopback ports, image digest, log
  path), `last-start-failure.json`, `console.log`, and QEMU output logs.

### Android instance storage and ADB

On Linux (`bare`) and remote Docker hosts, each profile stores its Android `/data` in its
configured host directory (`data_dir`, plus an optional shared base `data_base_dir`). Remora
communicates with running Android containers through your local `adb` client and its standard ADB
key pair.

### Optional Google checkin identity snapshot

If an Android instance runs Google Services Framework, status probes read the device's GSF
`android_id` and checkin security token and save a local snapshot so `remora certify --restore` can
recover the identity after a `/data` rebuild. The snapshot is stored under
`$XDG_DATA_HOME/remora/checkin/` (`%LOCALAPPDATA%\remora\checkin\` on Windows) in an owner-only
directory (`0700`) as an owner-only file (`0600`).

### Optional Phone Link credentials and paired devices

If you use Phone Link (`remora link` / the workspace **Phone** page) to access desktop or Android
apps from your phone:

- **On your computer** (`$XDG_DATA_HOME/remora/link/` or `%LOCALAPPDATA%\remora\link\`): Remora
  generates a local ECDSA P-256 TLS private key (`host.key`, owner-only) and self-signed
  certificate (`host.crt`), stores paired phones in `devices.json` (device name, SHA-256
  certificate fingerprint, and pairing timestamp), and writes a temporary `pairing.json` holding
  only the SHA-256 hash and 10-minute expiry of a one-time pairing token. `pairing.json` is deleted
  as soon as the token is used.
- **On the Android phone** (Remora Phone APK, with Android cloud backup disabled via
  `android:allowBackup="false"`): the app generates its own key pair in the Android Keystore, stores
  paired computer names, pinned certificate fingerprints, reachable addresses, and session settings
  in private `SharedPreferences`, and caches fetched app icons in its private cache directory.
  Camera permission is used only on-device if you scan a pairing QR code; pasting the pairing URI
  works without camera access.

### Optional Reddit login helper

Only when you explicitly run `remora reddit-login`:

- In GUI mode, Remora opens `https://www.reddit.com/login/` in an off-the-record (in-memory) Qt
  WebEngine profile so cookies are not persisted to disk by the browser view. After you sign in and
  Reddit sets the `reddit_session` cookie, Remora queries `https://www.reddit.com/api/me.json` to
  read your username and transfers the session into the target Android container's Reddit app
  DataStore files and Android `AccountManager` SQLite databases (`accounts_ce.db`, `accounts_de.db`).
- Temporary staging files are written in an owner-only directory (`0700`) with owner-only
  permissions (`0600`) and deleted when the command finishes (including owner-only `mktemp` files
  staged over `scp` on a remote Docker host).
- In headless CLI mode (`--cookie -`), the session cookie is read from standard input rather than a
  command-line argument so it is not exposed in process listings.
- Remora does not retain your Reddit password or session cookie outside the target Android
  container.

### Desktop integration, runtime state, and caches

- **App launchers and icons:** When `desktop_menu` is enabled (the default), Remora writes per-app
  launchers and rendered icons from your Android instances into your desktop application menu
  (`~/.local/share/applications/` on Linux; your user Start Menu folder and
  `%LOCALAPPDATA%\remora\menu\` on Windows).
- **Runtime registries and caches:** Remora keeps local per-session mirror lock/registry files
  (`$XDG_RUNTIME_DIR/remora-mirrors/` on Linux; `%LOCALAPPDATA%\remora\mirrors\` on Windows), last
  deploy status (`last-up/`), and image/Play/add-on download caches and receipts under
  `$XDG_CACHE_HOME/remora/` (`%LOCALAPPDATA%\cache\remora\` on Windows) and
  `$XDG_DATA_HOME/remora/` (`%LOCALAPPDATA%\remora\` on Windows).
- **Optional appearance sync (`appearance_sync=true`, off by default):** Reads your desktop
  wallpaper image or background color and desktop accent color, and sends the encoded wallpaper
  JPEG and accent color hex value over `adb` to the Remora Appearance companion app on your Android
  instance.
- **User-initiated exports and media:** Screenshots (`.png`), recordings (`.mp4`/`.mkv`), and
  exported APKs are created only when you explicitly invoke those commands or buttons and are saved
  only to the paths you choose.

---

## 2. Local, guest, Android-device, and remote-host traffic

- **Local desktop ↔ local Android container (`bare` on Linux):** Docker commands travel over the
  local Docker daemon Unix socket. ADB connects over loopback (`127.0.0.1:<host_adb_port>`) by
  default unless you configure `adb_bind` or `network_mode=macvlan`. Mirror video, audio, and
  control travel through a local ADB port forward (`127.0.0.1:27183–27199`) to the in-image mirror
  agent's abstract Unix socket. Optional host-side GPU rendering/encoding uses local Unix sockets.
- **Windows desktop ↔ managed Linux guest:** QEMU runs with user-mode NAT networking. Its QMP
  monitor, SSH port, and forwarded ADB ports bind exclusively to `127.0.0.1`, so external hosts
  cannot connect directly to the guest. Guest management traffic travels over loopback SSH using
  the dedicated Ed25519 key pair and pinned host key. Outbound network connections initiated inside
  the guest or its Android containers traverse QEMU's NAT over your PC's network.
- **Desktop ↔ remote Linux host (`remote` target):** Container lifecycle, probes, script staging,
  and optional image/Play/add-on operations travel over your OpenSSH (`ssh` / `scp`) connection to
  `ssh_host`. ADB connects to `<host>:<host_adb_port>` (or the container's `macvlan` LAN address);
  standard ADB connections are not encrypted on the wire unless you tunnel them or use a VPN. On a
  `remote` target, the container's ADB port is published on all host interfaces by default unless
  restricted via `adb_bind` or a host firewall.
- **Android container network traffic:** Android itself and apps you install inside it initiate
  their own network traffic according to your profile's `network_mode` (`bridge` or `macvlan`),
  `dns`, and system proxy (`proxy_type`, `proxy_host`, `proxy_port`) settings. Remora does not
  intercept, inspect, or log in-Android app traffic.
- **Computer ↔ paired phone (Phone Link, optional):** Inactive unless you start `remora link serve`
  (or click **Start** on the workspace **Phone** page). Connections use **TLS 1.3** with mutual
  SHA-256 certificate pinning directly over your LAN or your own VPN (default TCP port `27200`).
  Remora does not route traffic through any external relay server.

---

## 3. Image and update downloads

- **No automatic Remora app update checks:** Remora does not automatically check for or download
  updates to the Remora desktop application. Clicking **Download companion APK** in the workspace
  simply opens `https://github.com/EtherAura/Remora/releases` in your default browser.
- **Official Android images:** When you run `remora images list|check|fetch`, connect a fresh
  Windows profile that needs the default public image (`remora24:x86_64-public`), or run
  `remora update-watch` on a profile tracking the official image, Remora fetches the signed catalog
  (`index.json`, `index.json.sig`) and, when downloading, the image archive over **HTTPS only**
  from GitHub Releases (`https://github.com/EtherAura/Remora/releases/download/android-images/`).
  Downloads execute on the target Docker host (local Linux host, remote SSH host, or Windows
  managed Linux guest). GitHub and its content delivery network receive standard HTTPS request
  metadata (such as IP address and requested asset URL) under GitHub's privacy policy.
- **Custom image sources (optional):** If you configure third-party `https://` mirrors or SSH image
  sources in Settings, Remora contacts them only when you list or fetch from them.
- **Optional Google Play overlay (`remora play-install` / `google_play=true`, off by default):**
  Requires your explicit acceptance of the versioned provider terms before any network request is
  made. The pinned LiteGapps archive is downloaded directly on the Docker host from SourceForge
  (`downloads.sourceforge.net`), verified against pinned SHA-256 hashes and signing certificate
  lineages, and layered locally (`org.remora.play.local_only=true`). Once installed, Google Play
  Services and apps you sign into communicate with Google under Google's terms and privacy policy.
- **Optional add-ons and source builds (off by default):** If you run `remora build --source` or
  fetch optional third-party payloads (such as the Magisk add-on), Remora contacts the configured
  upstream source or release hosts (for example `github.com/LineageOS/android.git`,
  `android.googlesource.com`, or `github.com/topjohnwu/Magisk`) and verifies pinned hashes for
  fetched payloads.
- **Optional in-Android app update sweep (`auto_update_apps`, off by default):** Only triggers app
  updates inside Android after a connect if you explicitly enable it.

---

## 4. Display, input, audio, camera, shared folders, and clipboard behavior

### Desktop mirror (`remora mirror` and per-app Android windows)

- **Display and audio:** The in-image mirror agent captures the Android display (or a per-app
  virtual display) and, only when `audio=true` (off by default), Android's audio output. Streams
  travel locally to `remora mirror` for rendering and playback and are not written to disk unless
  you explicitly start a screenshot (`remora shot`) or recording (`remora record`).
- **Input:** Pointer, touch, scroll, and keyboard events are sent to Android only while a Remora
  mirror window has focus (unless you explicitly enable Linux evdev passthrough via
  `shared_inputs`). Remora does not capture or log keystrokes from other desktop applications.
- **Clipboard:** While a mirror window is open, plain-text clipboard updates copied inside Android
  are pushed by the in-image agent to your desktop clipboard. Your desktop clipboard is sent to
  Android only when you press `Ctrl+V` inside the mirror window. Clipboard text is held only in
  memory during transfer and is never logged or saved by Remora.

### Optional Phone Link host agent (`remora-host-agent`)

Active only when you start Phone Link and open a computer app session from a paired phone:

- **Display and audio:** Captures only the dedicated virtual monitor/output created for the active
  phone session (DXGI Desktop Duplication on the Virtual Display Driver monitor on Windows;
  PipeWire/KWin virtual output on Linux Plasma) and that app's audio (WASAPI process loopback on
  Windows; per-session PipeWire/PulseAudio sink on Linux), streaming directly to the paired phone
  over pinned TLS 1.3. The virtual monitor is detached when the session ends.
- **Input:** Injects touch, pointer, scroll, and keyboard input sent by the paired phone into the
  active session window on your computer's desktop seat.
- **Clipboard:** While a Phone Link computer session is active, plain-text clipboard changes sync
  bidirectionally between your desktop clipboard (Windows `WM_CLIPBOARDUPDATE` / Linux Klipper
  D-Bus) and the paired phone over the pinned TLS 1.3 connection.

### Optional device and folder passthrough

- **Shared folders (`shared_folders`, unset by default):** Mounts only the host directories you
  explicitly specify into Android at `/sdcard/<name>`.
- **Cameras (`camera_devices`):** Passes Linux `/dev/video*` nodes only when the `camera_v4l2`
  feature is enabled (and can be cleared to pass none).
- **Shared input devices (`shared_inputs`, unset by default):** Shares only the Linux input devices
  you explicitly name with Android.

---

## 5. Diagnostic contents

Remora **never** uploads diagnostic files automatically. Diagnostic bundles are created locally
only when you run a diagnostic command, and local logs stay on your machine unless you attach them
to a bug report.

- **`remora guest diagnose` (Windows / managed guest):** Writes
  `%LOCALAPPDATA%\remora\guest\diagnose.txt` without starting or stopping the guest. It contains:
  - Remora version, operating system name, kernel version, and CPU architecture;
  - Guest image and state directory paths (**which can contain your Windows account username**, for
    example `C:\Users\<username>\AppData\Local\remora\guest`);
  - Startup readiness check results (OpenSSH Client path, Hypervisor Platform and CPU
    virtualization status, guest files, QEMU binary path, provisioning/running state, SSH and
    Docker probe results and error output);
  - Accelerator name, guest image SHA-256 digests, and loopback port numbers (QMP, SSH, ADB);
  - Up to the last 40 lines of QEMU's output log and the last 80 lines of the Linux guest's
    `console.log`.
  - It does **not** include SSH private keys, certificates, or Android `/data` contents.
- **`remora doctor [<profile>] [--stdout]`:** Writes `remora-doctor-<profile>-<timestamp>.txt` in
  the current working directory (or prints to standard output with `--stdout`). It contains:
  - Generation timestamp, profile name, backend, and resolved configuration summary (`image_tag`,
    `container`, ADB target, display dimensions, GPU mode/node, and `ssh_host` if set);
  - Live status probe JSON (container state, host GPU render node/driver, Docker group/daemon
    status, last `remora up` outcome, and — if Google Services Framework is installed — the device's
    GSF `android_id`; the checkin security token is **not** included);
  - Readiness checks, ADB/Docker/image/container version metadata, Docker host
    `vm.watermark_scale_factor`, basic Android device properties (`ro.build.fingerprint`, gralloc,
    EGL, boot state, uptime), and the **last 400 lines of `adb logcat`** (which may include
    Android app package names or messages logged by apps inside Android).
- **Windows host agent log (only when Phone Link runs on Windows):**
  `%LOCALAPPDATA%\remora\host-agent.log` (and at most one rotated file, `host-agent.log.1`) records
  host-agent startup, display/encoder selection, and FFmpeg warnings. It does not record clipboard
  text, keystrokes, or video/audio frames, though it may include app identifiers, display sizes, or
  local file paths.

**Before attaching any diagnostic file or log to a public issue**, review it and redact account
usernames, file paths, hostnames, IP addresses, `gsf_android_id`, or app logcat entries you do not
want made public.

---

## 6. Retention and deletion

Remora keeps local configuration, keys, caches, and Android data only on your own devices until you
reset or delete them:

- **Ephemeral and bounded items:** Phone Link pairing tokens expire after 10 minutes and are
  deleted immediately upon use. Official image archives are deleted from the download cache once
  imported into Docker, and older official releases beyond the active and rollback copy are pruned
  automatically. `host-agent.log` rotates to a single previous copy (`.1`). Reddit login temporary
  staging files are deleted when the command completes.
- **Reset one Android profile's data:** Run `remora reset-data <profile> --yes` (Linux `bare`), or
  remove the profile's `data_dir` on its Docker host.
- **Reset the Windows guest system disk (keeping Android data):** Run `remora guest reset-system`.
- **Delete all Windows guest data (images, containers, Android `/data`, guest keys, and
  `diagnose.txt`):** Run `remora guest stop`, then delete `%LOCALAPPDATA%\remora\guest\`.
- **Remove all Remora data on Windows:** Uninstall Remora from **Settings → Apps** (which stops the
  guest and host agent, removes program files, Start Menu entries, and the Remora-installed Virtual
  Display Driver, while leaving `%LOCALAPPDATA%\remora\` intact so upgrades do not erase your
  Android data). To erase all remaining data, delete `%LOCALAPPDATA%\remora\` and
  `%LOCALAPPDATA%\cache\remora\`.
- **Remove all Remora data on Linux or FreeBSD:** Uninstall the package, optionally run
  `remora apps --remove-all` and `remora service <profile> --remove`, and delete
  `~/.config/remorarc`, `~/.local/share/remora/`, `~/.cache/remora/`, and any per-profile
  `~/.remora-*` data directories (along with any Docker containers/images you no longer want).
- **Unpair phones and remove Phone Link data:** Run `remora link forget <name>` (or use the **Phone**
  page in the workspace), or delete `$XDG_DATA_HOME/remora/link/` (`%LOCALAPPDATA%\remora\link\`).
  On your phone, clear app storage or uninstall the Remora Phone app.
- **Delete diagnostics and media:** Delete any `diagnose.txt`, `remora-doctor-*.txt`,
  `host-agent.log*`, `.png`, or `.mp4`/`.mkv` files you created.

---

## 7. Transmission and sharing

- EtherAura does not collect, receive, sell, rent, or share your personal data.
- Network transmissions occur only to:
  1. Hosts and devices you explicitly configure or pair (`ssh_host` remote Docker hosts, paired
     phones via Phone Link, or local ADB/Docker endpoints).
  2. GitHub Releases (`github.com/EtherAura/Remora`) when you fetch or check official Android
     images, or third-party download/source hosts you opt into (custom mirrors, SourceForge for
     optional Google Play, upstream Git/release hosts for source builds or optional add-ons).
  3. Services contacted directly by apps you choose to run inside Android (or `reddit.com` if you
     explicitly invoke `remora reddit-login`).
  4. Any destination where you manually upload a diagnostic file, log, screenshot, or recording.

---

## 8. Safeguards, consent, and user controls

- **Loopback-only defaults:** On Windows, all managed guest ports (QMP, SSH, ADB) bind exclusively
  to `127.0.0.1`. On Linux `bare`, ADB binds to `127.0.0.1` by default.
- **Cryptographic verification and transport security:**
  - Managed guest SSH uses freshly generated per-machine Ed25519 keys with a pre-pinned host key.
  - Phone Link requires TLS 1.3 with mutual SHA-256 certificate pinning and single-use, hashed,
    10-minute pairing tokens.
  - Official Android image downloads enforce HTTPS-only transfers and redirects, Ed25519 catalog
    signature verification against the bundled release key, validity-window and monotonic sequence
    checks, archive SHA-256 verification, and Docker config ID checks before import.
  - Sensitive local files (Phone Link private keys and paired device lists, Google checkin
    snapshots, and temporary Reddit login staging files) are created with owner-only permissions
    (`0700` directories, `0600` files).
  - Release packages and installers publish SHA-256 checksums and Sigstore-backed GitHub build
    provenance attestations.
- **Explicit opt-in and user controls:**
  - Remote SSH targets, Phone Link, optional Google Play (with explicit versioned terms acceptance),
    optional add-ons, source builds, Reddit login, appearance sync, audio mirroring, automatic app
    update sweeps, shared folders, shared input devices, recordings, screenshots, and diagnostic
    reports all require explicit user configuration or invocation.
  - `remora plan` and `remora check` inspect resolved commands and host prerequisites read-only
    before deploying.
  - You control ADB network binding (`adb_bind`), container networking (`network_mode`), DNS
    (`dns`), and proxy (`proxy_type`, `proxy_host`, `proxy_port`) settings per profile.
- **Security boundaries:** See [SECURITY.md](SECURITY.md) for Remora's trust model (including the
  `--privileged` Android container boundary, Docker group privileges, and ADB root-shell access)
  and how to report vulnerabilities privately.

---

## Contact and updates

- **Privacy questions or issues:** [GitHub Issues](https://github.com/EtherAura/Remora/issues)
- **Security vulnerability reports:**
  [GitHub Private Security Advisories](https://github.com/EtherAura/Remora/security/advisories/new)

Updates to this policy are published directly in `PRIVACY.md` in the
[EtherAura/Remora](https://github.com/EtherAura/Remora) repository with full revision history.
