# Android Apps on the Desktop

This page covers using Android apps as if they were desktop applications: the application-menu
folder, per-app windows, freezing and waking the device, starting it at login, and getting APKs
onto it and between instances.

## The application-menu folder

After each successful connect, Remora refreshes a launcher folder named after the profile in your
desktop's application menu, or in the Start menu on Windows. It holds one entry per installed
Android app, under the app's real icon, plus three entries for the device itself:

| entry | what it opens |
|---|---|
| *Android (mirror)* | the main mirror, bringing the device up first if needed |
| *Android (desktop)* | a separate desktop-mode display |
| *Android (PIP)* | the picture-in-picture toggle |

```sh
remora apps <profile>            # refresh the folder now (the device must be running)
remora apps <profile> --remove   # remove the folder (purely local)
remora apps --remove-all         # remove every profile's folder, deleted profiles' included
```

`desktop_menu=false` turns the automatic refresh off. Existing entries then stay as they are until
you refresh or remove them yourself.

On Linux the folder is a set of freedesktop `.desktop` files. On Windows it is a folder of
shortcuts in your Start menu, and the icons they show are kept in `%LOCALAPPDATA%\remora\menu`.
Remora changes only the shortcuts it wrote itself, so anything else in a Start-menu folder that
shares a profile's name is left alone. Uninstalling Remora removes the shortcuts.

## One app, one window

```sh
remora app <profile> <package>
remora app <profile> <package> --title "My App"
```

This launches one Android app in a window of its own, on its own Android display, and brings the
device up first if it is not running. It is what each generated menu entry runs. The window is
paired with its menu entry, so your desktop's taskbar shows the app's own name and icon, on
Windows as on Linux.

Each app opens in one of two window modes, recorded per app in the profile's `app_modes`:

| mode | the window |
|---|---|
| `freeform` (default) | a phone-shaped window. Resizing it reflows the app. Backing out of the app closes the window |
| `desktop` | a window at the configured desktop resolution |

An app with no entry gets `freeform`, and that choice is recorded the first time it is listed or
launched. To change one, edit `app_modes` (entries look like `<package>=desktop`) or use the
workspace. `freeform_display` sets the geometry of the phone-shaped window (default
`1080x2340/420`).

## Follow your desktop appearance

Remora Appearance lets a running Android 17 profile follow the wallpaper and accent on the
computer running Remora. Install it separately for each profile where you want it.

1. Connect the Android profile.
2. In **Apps → Appearance**, download `Remora-<version>-android-appearance.apk` from a release
   that includes it, or build the APK from source as described below. Choose **Install or update APK…**.
3. Open **Remora Appearance** in Android and turn on **Follow desktop wallpaper and accent**.

The Linux and FreeBSD clients follow the active KDE Plasma 6 Activity and use its primary
display for the wallpaper. Image, Slideshow and Picture of the Day use the image available
from Plasma or its cache. Windows follows the primary display’s wallpaper and the system
color exposed by Desktop Window Manager. For other desktops, or wallpapers from an unsupported
plugin, you can specify an image file and accent explicitly. Android adapts the accent to its
Material You palette. The wallpaper is applied to the Android home screen.

The watcher starts after installation and on subsequent connects. It listens for Activity and
wallpaper changes without polling while idle. Connect retries any pending change. Use
**Apps → Appearance → Disable sync** or switch off sync in Android. You can uninstall the
companion like any other Android app. Installing or removing the APK requires no image rebuild
or container restart.

Update Remora and the companion APK together to use the faster wallpaper and accent transfer.

On Gentoo, enable the off-by-default `appearance` USE flag on `app-emulation/remora` to include
the signed APK and the KDE login entry. Choose **Apps → Appearance → Install bundled companion**
or run `remora appearance install-bundled "Android 17"` to install the packaged APK in a profile.
At KDE login the entry starts watchers for profiles that already have sync enabled. An Android
instance that is off or asleep can stay that way until you connect to it.

```sh
remora appearance install "Android 17" /path/to/remora-appearance.apk
remora appearance disable "Android 17"
remora appearance watch "Android 17" --wallpaper ~/Pictures/wallpaper.jpg --accent 527D90
remora appearance enable "Android 17"
remora appearance remove "Android 17"
```

The foreground `watch` command supports `--once` for a single update. Stop the managed watcher
with `disable` before running it manually. If you build the APK from source,
`appearance/build.sh <Android SDK or AOSP source tree>` produces a debug-signed APK under
`appearance/out`. Android requires the same signing key for APK updates.

### The taskbar on another home app

If you use a home app other than the built-in launcher, **Remora Appearance** in Android also has
**Show the taskbar on the home screen**. It is on by default. Turn it off to keep the home screen
clear and see the taskbar only in apps. The navigation buttons stay either way, and the taskbar
is always hidden in Recents. The option works whether or not the app follows your desktop's
wallpaper. It needs an Android image that supports it, and says so if yours does not.

With gesture navigation, Android tucks the taskbar away until you swipe up. There the option
decides whether a swipe up on the home screen brings it out.

## Sleep and wake

```sh
remora sleep <profile>   # freeze the device
remora up <profile>      # wake it
```

`remora sleep` freezes the whole device in place with `docker pause`: it uses no CPU and the
session is fully preserved. The next `remora up`, or a connect from the workspace, wakes it in
about a second instead of a cold boot. While it sleeps, the Runners page shows it as asleep, and
`remora status` reports `"asleep": true` with `"running": false`.

### Auto-sleep

Set `auto_sleep_minutes` in the profile to freeze the device automatically after that many minutes
with no mirror window attached. It is off by default. The setting is enforced by a watcher,
`remora auto-sleep [<profile>]`, which the login service below installs for you. The watcher
re-reads the configuration as it runs, so changing the setting needs no restart. After an upgrade
the installed watcher restarts itself on the new `remora`, and its idle count then starts over.

## Start the device at login

```sh
remora service <profile>            # install and enable
remora service <profile> --remove   # disable and remove
```

`remora service` writes systemd user units into `~/.config/systemd/user` and enables them:

| unit | what it does |
|---|---|
| `remora-<profile>.service` | runs `remora up` at login and `remora sleep` at logout, so the next login resumes the session |
| `remora-updater-<profile>.service` | runs `remora update-watch`, the host half of the in-Android updater |
| `remora-autosleep-<profile>.service` | runs `remora auto-sleep`, which does nothing until `auto_sleep_minutes` is set |

The units belong to your graphical session. To start the device without logging out and in:

```sh
systemctl --user start remora-<profile>.service
```

Characters in the profile name other than letters, digits, `_`, `.` and `-` become `-` in the unit
name. The command prints the exact names it installed.

Two profiles can end up with the same unit name: `my phone` and `my-phone` do, and so do `updater-x`
and the update watcher of `x`. `remora service` then refuses, names the other profile, writes
nothing and exits with status 2. It also refuses a name that is too long for a unit file.

If a unit cannot be written or enabled, or systemd cannot be reached, `remora service` says what
failed, lists only the units it did install and exits with status 1. Fix the cause and run it again.

Units written by an older Remora can be wrong when the profile name contains `%`, `$`, `"` or `\`,
or when the path of the `remora` program contains a space. Run `remora service <profile>` again to
replace them with corrected ones.

Renaming a profile in the workspace removes its login service and watchers, which also puts the
device to sleep if it was running from that service. Run `remora service` with the new name to
install them again.

If the device is not up after a login, run `remora status <profile>`. Its `last_up` field says how
the last `remora up` ended, and which step failed if one did. Below the JSON, a warning gives the
`journalctl` command that shows that run's log.

The login service needs systemd, so `remora service` refuses on Windows and writes nothing there.
`remora auto-sleep` and `remora update-watch` still run in the foreground. Deleting a profile on a
machine without systemd has no units to disable, and removes only the profile.

## Installing an APK

```sh
remora install app.apk
remora install <profile> -r app.apk
```

This pushes and installs an APK through adb. Flags such as `-r` and `-g` pass straight to
`adb install`. Before installing, Remora switches off the Play Protect verifier for adb installs,
so an unknown APK cannot sit for minutes in the upload-consent prompt.

With the `gapps` or `microg` feature in the image you can also install from the store inside
Android.

## Moving apps between instances

Three commands move installed APKs, split APKs included. Each endpoint is a profile name or a raw
adb target written as `host:port`.

| command | what it does |
|---|---|
| `remora export-apks <from> <dir> [--packages a,b]` | saves each app to `<dir>/<package>/` |
| `remora import-apks <to> <dir> [--dry-run]` | installs `<dir>/<package>/*.apk`, or any loose `.apk` files in `<dir>` |
| `remora transfer-apps <from> <to> [--dry-run] [--packages a,b] [--with-data]` | moves apps directly from one device to another |

For `export-apks` and `transfer-apps`, leaving out `--packages` includes every third-party app.

**App data is not transferred.** Apps arrive as fresh installs, logged out. `--with-data` on
`transfer-apps` also carries each app's data, but it is experimental and needs root on both sides,
and a data failure leaves the app installed but logged out. When both sides are profiles,
window-mode preferences ride along for the transferred apps.

## Keeping apps working

| setting | default | what it does |
|---|---|---|
| `arm_apps` | none | packages pinned to their arm64 build, for apps whose x86_64 build is absent or broken |
| `arm_guard` | on | after each connect, re-fetches a pinned package that Play updated back to x86_64 |
| `auto_update_apps` / `auto_update_hours` | off / 24 | runs the Play update sweep after a connect when this many hours have passed |
| `shared_folders` | none | host directories visible in Android under `/sdcard/<name>` |

Changing `shared_folders` recreates the container on the next connect.

## Google sign-in and Play certification

An uncertified device may be refused Google sign-in. `remora certify` reports state; it does not
certify a device. Android ID registration and identity spoofing do not grant a Google licence or
establish permission to run GApps on Remora. The selected optional add-on design uses a separate
third-party download and local installation with explicit user acceptance of its terms and
limitations; see the [feasibility evaluation](../WINDOWS_AND_IMAGE_FEASIBILITY.md).

For an existing locally configured instance, `remora certify [<profile>]` prints its Play Protect
state and the `android_id` to register with Google, and tells you the next step. Registration happens on Google's site under
your own login, so Remora cannot do it for you. After registering, run
`remora certify --recheck`.

Remora saves a copy of the checkin identity whenever `remora certify` reads a healthy one off the
device, so run it once on a working instance. After you rebuild that instance's data,
`remora certify --restore` writes the saved identity back.

## The in-Android updater

Every Android 17 image, the public one included, has *System updates* under Android's system
settings. A container cannot update itself, so the host does it: `remora update-watch` writes what
the screen shows and acts on its *Download and apply* button. The login service installs that
watcher, so a device set up with `remora service` needs nothing else.

The screen offers two kinds of update:

- **A new public release.** When the profile deploys the official image (`remora24:x86_64-public`
  from its features, not pinned to one version), the watcher checks Remora's signed release
  catalog every six hours. Remora publishes a release about once a week, when the Android source
  or Remora's own image has changed. A newer release appears with its size, and nothing is downloaded until
  you press the button. The host then downloads it, checks it against Remora's signing key,
  imports it, and keeps the previous image for `remora images rollback`. If the profile has Google
  Play, the Play layer is built again over the new image. Your apps and data are kept, and the
  device restarts once. While the host works, the screen shows each step: how much of the
  download has arrived, the check and the import. It says the device is restarting only once the
  new image is on the host.
- **A newer image already on the host**, such as a source build you promoted or an image you
  fetched in the workspace. Applying it restarts the device on that image.

When an upgrade replaces the `remora` program, the watcher restarts itself on the new one at its
next pass, so an installed upgrade reaches the updater without logging out. An update being
applied at that moment finishes first, and a button press waiting for the watcher is kept. A
request for a new public release waits until the watcher has an answer from the catalog: right
after the watcher starts, with the network down, the request stays until the catalog can be
reached.

If an update fails, for example because the download was cut off or the disk is full, the screen
says so and the device keeps running the image it had. `remora images check --tag
remora24:x86_64-public` asks the catalog the same question from a terminal.

Each container gets its own updater directory under `~/.local/share/remora/updater/`, mounted into
the device at `/rezmods/updater`. A container created before Remora mounted it is recreated on the
next connect, with its data kept.
