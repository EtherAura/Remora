# CLI Reference

This page lists every `remora` command with its arguments and what it does. It follows the usage
text that `remora` prints with no arguments. Everything the workspace does is available here, so
the command line is also the way to drive Remora over ssh.

## Conventions

- **`<profile>` is optional almost everywhere.** A command that takes `[<profile>]` uses the
  active profile when you leave it out. The active profile is `active_instance` in
  [the configuration file](Configuration.md).
- **A named profile must exist.** Naming one that does not exits with status 2 and lists the
  profiles that are configured.
- **`--backend bare|remote`**, on the commands that take it, overrides the target the profile
  would resolve to.
- **`--help` or `-h` after a command prints the usage** and does not run the command. The
  passthrough commands `shell`, `logcat`, `install` and `prop` are exempt, because their arguments
  belong to the tool they hand them to.
- **An unknown command is an error**: it prints the usage and exits with status 2. `remora`,
  `remora help`, `remora --help` and `remora -h` print the usage and exit 0.

## Inspect and diagnose

| command | what it does |
|---|---|
| `remora plan [<profile>] [--backend bare\|remote]` | Dry run. Prints the resolved `docker run` command and the mirror command, with notes on a codec fallback, macvlan networking, the `/data` layout and the image's CPU tuning |
| `remora status [<profile>] [--backend …]` | Read-only live state of the target and host capabilities, as JSON, followed by plain-text warnings when something is wrong. `last_up` is how the device's last `remora up` ended: its time, result, exit code and any failed step |
| `remora check [<profile>] [--backend …] [--ssh-host user@host] [--gpu-host]` | Readiness of the target: what is missing and how to fix it. `--ssh-host` overrides the profile's ssh host, `--gpu-host` adds the GPU rows. Exits 0 when ready, 1 when not |
| `remora doctor [<profile>] [--stdout]` | Diagnostics bundle: probes, versions, device properties and recent logcat in one file. Writes a timestamped file in the current directory and prints its path. `--stdout` prints the report instead |
| `remora certify [<profile>] [--recheck] [--restore]` | Report Play Protect state and the `android_id`. `--recheck` asks for a fresh checkin first. `--restore` writes back the saved checkin identity after a `/data` rebuild. This command does not grant Google licensing or device certification |

## Run the device

| command | what it does |
|---|---|
| `remora up [<profile>]` | Connect. Deploys and boots first when the instance is not running, wakes it when it is asleep, attaches when it is already up |
| `remora reconnect [<profile>] [--backend …]` | Attach to an already-running instance: adb and mirror only, no bring-up |
| `remora sleep [<profile>]` | Freeze the device with `docker pause`. `remora up` wakes it in about a second |
| `remora auto-sleep [<profile>]` | Idle watcher: freezes the device after `auto_sleep_minutes` with no mirror window. Runs until stopped |
| `remora service [<profile>] [--remove]` | Install and enable systemd user units: up at login, sleep at logout, plus the update and auto-sleep watchers. Exits 1 when a unit could not be written or enabled, and lists only the units it installed. Exits 2 and writes nothing when another profile has one of the same unit names. `--remove` stops, disables and deletes them and their `.service.d` drop-in directories; it works for a profile that no longer exists, and exits non-zero, keeping that unit's files, when a unit cannot be stopped or disabled. Linux only: on Windows it writes nothing and exits 2 |
| `remora watch-boot [<profile>]` | Restart the device and attach the mirror during boot, to see the boot animation |
| `remora update-watch [<profile>]` | Serve the in-Android updater: show the device whether a newer image is on the host or, for the official image, in Remora's signed catalog, and on *Apply* download it if needed and redeploy onto it. Runs until stopped |
| `remora reset-data [<profile>] --yes` | Factory reset: delete the profile's `/data`, and its application-menu folder with it. `bare` only. Without `--yes` it explains what would be deleted and does nothing |

## Windows

| command | what it does |
|---|---|
| `remora app <profile> <pkg> [--title <name>]` | Launch one Android app in its own window, bringing the device up first if needed |
| `remora apps [<profile>] [--remove]` | Refresh the profile's application-menu folder (the Start menu on Windows; the device must be running), or remove it |
| `remora apps --remove-all` | Remove every profile's menu folder, including those of profiles that no longer exist |
| `remora desktop [<profile>]` | Open a separate desktop-mode display, with no specific app |
| `remora pip [<profile>]` | Toggle a small always-on-top second mirror. The device must be up |
| `remora record [<profile>] [<out.mp4>]` | Relaunch the mirror with recording on. Close the mirror window to finish the file |
| `remora shot [<profile>] [<out.png>]` | Save a device screenshot. No mirror needed |
| `remora link serve [--port N]` | Let paired phones in (a preview, for the coming phone app): this computer's apps while `remora-host-agent serve` runs, and every profile whose device is up. TLS on port 27200, both sides pinned by certificate. On Windows it starts `remora-host-agent.exe` itself |
| `remora link pair [--port N]` | Show a one-time pairing code, as a link and a QR code. It works once, for ten minutes. On Linux, `systemctl --user enable --now remora-link.service` keeps `link serve` running with the session |
| `remora link devices` / `remora link forget <name>` | List the paired phones / unpair one. The workspace's Phone page does all of `link` with buttons, the QR code included |
| `remora rotate [<profile>] [landscape\|portrait\|landscape-flip\|portrait-flip\|0-3\|auto]` | Rotate the device display. With no value it prints the current rotation |

## On the device

| command | what it does |
|---|---|
| `remora shell [<profile>] [cmd…]` | `adb shell` on the device. Interactive without a command |
| `remora logcat [<profile>] [args…]` | Stream the device log. Arguments pass through to `adb logcat` |
| `remora prop [<profile>] [get <key> \| set <key> <value>]` | Read or write Android properties. With no verb it prints them all |
| `remora install [<profile>] [-r\|-g\|…] <apk>` | Push and install an APK. Flags pass through to `adb install` |
| `remora appearance install [<profile>] <apk>` | Install the optional Remora Appearance APK and start the host watcher |
| `remora appearance install-bundled [<profile>]` | Install the APK included in a build with companion packaging |
| `remora appearance enable\|disable\|remove [<profile>]` | Manage the watcher or uninstall the companion |
| `remora appearance watch [<profile>] [--once] [--wallpaper <file>] [--accent <RRGGBB>]` | Run appearance sync in the foreground, optionally with explicit inputs |
| `remora appearance login` | Start watchers for profiles with appearance sync enabled. Used by the KDE login entry |
| `remora push-app [<profile>] <dir>` | Copy a companion-app directory (one containing `<Name>.apk`) to the docker host, and print the `companion_apps=` line to add |
| `remora reddit-login [<profile>]` | Log the Reddit app in through an embedded reddit.com login window |
| `remora reddit-login [<profile>] --user <name> --cookie -` | The same, headless: the captured session cookie is read from stdin |
| `remora gboard-reset [<profile>] [--wipe] [--yes]` | Un-pin Gboard's on-screen keyboard without losing its data. `--wipe --yes` falls back to clearing all Gboard data |

For `shell`, `logcat`, `prop` and `install`, the first argument is taken as a profile only when it
names one that exists. Anything else passes to adb untouched, so `remora shell ls -l` runs on the
active profile. On Linux remora replaces itself with adb. On Windows adb runs on the same console,
remora waits for it, and the command exits with adb's exit code.

## Build

### Official images

```bash
remora images list
remora images check --tag remora24:x86_64-public
remora images fetch --tag remora24:x86_64-public
remora images rollback --tag remora24:x86_64-public
remora images cleanup-plan --tag remora24:x86_64-public
```

`images list` prints the signed catalog of Remora's public, redistributable Android 17 images. A
new release is published about once a week, when the Android source or Remora's own image has
changed, and replaces the previous one in the catalog.
`images check` says whether the catalog's release is newer than the image this host has under that
tag, without downloading anything. A host that built a newer image itself is not offered an older
release.
`images fetch` downloads one and imports it, after checking the catalog's signature and validity
and the archive's SHA-256, Docker identity and tag. Anything that fails a check is refused before
Docker sees it. The image is imported under an immutable version tag and then tagged
`remora24:x86_64-public`. The downloaded archive is removed once that succeeds; an import that
fails keeps it, so trying again does not download it again. A previous image with that name is
kept as `remora-rollback:public-…`. The release before that one then goes, with its tags and the
Google Play layer installed over it, so updates keep two releases on disk, not every one: the
current one and the one `images rollback` restores. Anything a container or another kept image is
built on stays, and so does an image with a tag of yours; when a fetch cannot tell (after a first
install or a rollback), it removes nothing.
`images rollback` restores it; Android data is never touched. Add `--host user@host` to run on that
Docker host. On Windows, which has no local Docker, a command without `--host` runs on the active
profile's `ssh_host`, and is refused when the profile has none. `--source` names another signed
catalog location. The workspace's **Official downloads** button adds the same source to the Image
library.

`images cleanup-plan` previews what the next fetch would remove, using local import receipts for the
current user and the Docker inventory on the selected host. The JSON result lists candidate `tags`,
retained image IDs and `remove`, every tag the cleanup would drop (Play layers first) with its
image. It protects current and rollback images, images used by running or stopped containers,
whatever a kept image is built on, and images with other tags or without a Remora rollback alias.
Incomplete or changed observations fail the command. The plan itself changes nothing.

The public image is x86_64 only. It has no Google apps and no ARM translation, so apps that ship
only ARM native code refuse to install on it. Add Google Play locally with `play-install` below.

### Optional Google Play

`remora play-install --show-terms` displays the provider, terms and acceptance version for the
optional Google Play package. Installation requires an already loaded, Google-free **Android 17
(SDK 37), x86_64** base. It creates a separate local image without compiling AOSP:

```bash
remora play-install --base YOUR_BASE_TAG --accept-terms litegapps-a17-20261001-v1
```

Add `--host user@host` to execute on that Docker host. Only Remora's helper source and manifest
are copied over SSH; that host downloads the payload directly. On Windows the active profile's
`ssh_host` is used when `--host` is absent, and `--show-terms` is printed by Remora itself. A remote Docker context is refused;
use `--host` instead. Python 3 and Docker must be available there. `--archive /host/path/file.zip`
uses an already downloaded copy of the exact pinned archive. `--tag remora-local:NAME` names the
derived image; otherwise its name includes the base and installer recipe hashes. Other tag
names and overwriting a different existing image are refused.

Select the resulting tag for a **fresh instance**. Existing profiles, running containers and
Android data are unchanged. To keep a profile on Google Play across image updates, set
`google_play=true` and `play_terms=<acceptance version>` in it instead, or tick **Add Google Play
services** on the Image page: `up` then builds or reuses the overlay over the profile's current
image, on its Docker host, before it deploys, and `plan` names the image the overlay goes on. Google/microG conflicts, wrong SDK/ABI, unsafe base links/ONBUILD
instructions and mismatching payloads are rejected before building. The cache and receipts live
on the Docker host at `${XDG_CACHE_HOME:-~/.cache}/remora/play/`, accessible only to that user.
The receipt binds the source, archive/APK hashes and audited certificate identities, local
permission adjustment, accepted terms, immutable base, recipe and result image.
If the receipt is missing or unreadable, the existing overlay is not trusted: the next `up` or
`play-install` builds it again from the pinned package, which is downloaded again if the cached copy
is gone too, and moves the tag to the result. An existing image with other labels is still refused.
If the rebuilt image's ID differs, `up` recreates a running device on it and keeps its Android data.

```bash
remora play-install --rollback remora-local:NAME
```

Rollback removes that overlay tag only after checking its original base still exists and no
running **or stopped** container uses the overlay image. Remove the disposable container first,
retaining its data if needed. Rollback does not erase apps/accounts from Android data; use the
original base with its original data, or a fresh instance. It does not revert a Google login.

The package is proprietary, the installer licence grants no Google APK licence, and Remora is
not Google licensed or certified. Service access, Play Integrity, DRM and app compatibility are
not guaranteed. Keep derived images private. See [source and terms](../GOOGLE_PLAY_SOURCE_TERMS.md)
and [public image policy](../IMAGE_MIRROR.md). The public base, `remora24:x86_64-public`, is
the image this installer is meant for. The overlay it creates is private and is never published.

### Build commands

| command | what it does |
|---|---|
| `remora recipe [<profile>] [--base <tag>]` | Print the custom-image Dockerfile for the profile's features. `--base` layers onto that image instead of the best-matching registered tag |
| `remora build [--tag <tag>] [--base <tag>]` | Build that recipe for the active profile, as a Docker overlay. `--tag` names the result |
| `remora build --source [<profile>]` | Full source build of the profile's image: the same chain the workspace runs. A profile with the `public_release` feature builds the redistributable `remora24:x86_64-public` image, and the build fails if the release audit does. On Windows it needs `source_host` |
| `remora images list\|check\|fetch\|rollback\|cleanup-plan [--tag <tag>] [--source <url>] [--host <user@host>]` | List, check for a newer release of, verify and import, roll back, or preview obsolete tags for an official signed image. Every action but `list` needs `--tag`. See above |
| `remora venus-build [--dir <dir>] [--tag <version>\|latest]` | Build and install the NVIDIA Venus host renderer. `--dir` sets the install root, `--tag` the guest-library release |

## Move apps between instances

| command | what it does |
|---|---|
| `remora transfer-apps <from> <to> [--dry-run] [--packages a,b] [--with-data]` | Move installed APKs between devices. App data is not moved unless you add the experimental `--with-data` |
| `remora export-apks <from> <dir> [--packages a,b]` | Save installed APKs to a local directory |
| `remora import-apks <to> <dir> [--dry-run]` | Install APKs from a local directory |

`<from>` and `<to>` are a profile name or a raw adb target written as `host:port`.

For `transfer-apps` and `export-apks`, omit `--packages` to select every third-party app.
To select specific apps, use a comma-separated list such as `--packages "a, b"`.
Remora trims each name and ignores blank entries.

All three commands exit with code 2 before moving anything if you give an unknown or
repeated option, an extra name, or `--packages` without at least one package name.

## The workspace and the version

| command | what it does |
|---|---|
| `remora gui` | Launch the config workspace |
| `remora --version` | Print Remora's version. `remora version` does the same |

## The mirror client

`remora mirror` is the mirror client itself. It is not in the usage text because you do not
normally start it by hand: `up`, `reconnect`, `app`, `desktop`, `pip` and `record` launch it with
the right arguments. `remora plan` prints the client command a profile resolves to.

One case is by hand, for now: `remora mirror --agent-socket <path> --new-display WxH/dpi
--start-app <app>` shows one of this computer's own Linux apps, served by `remora-host-agent serve`
(a preview, KDE Plasma 6 only). `<app>` is the app's desktop-file id, such as `org.kde.kcalc`, and
`--list-apps` with the same socket lists them, and with `--audio` the app's sound plays in the
mirror instead of on this computer's speakers. The agent's socket is
`$XDG_RUNTIME_DIR/remora-host-agent/agent.sock`.

## Exit status

| status | meaning |
|---|---|
| 0 | success. For `check`, the target is ready |
| 1 | the command ran and failed. For `check`, the target is not ready |
| 2 | the request was refused before anything ran: an unknown command, an unknown profile, missing arguments, a refused `--backend` value, or a refused build configuration. A few commands also use it when they cannot proceed, such as `pip` when the device is unreachable |
