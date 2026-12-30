# Changelog

All notable changes to Remora are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Remora uses
calendar versions, `YYYY.MM.PATCH`: the year and month of the release, then a patch number.

## [Unreleased]

## [2026.12.9] - 2026-12-30

### Changed

- Host-encoded H.264 and H.265 mirrors now release the NVIDIA decoder and video
  textures after five seconds on a hidden desktop or in a minimized window.
  The NVIDIA encoder also releases its buffers when all viewers are hidden and
  nobody is recording. Audio and controls stay connected. The picture may take
  a moment to refresh when you return.
- The Arch package now depends on `libgcc` and `libstdc++` instead of `gcc-libs`,
  which Arch is replacing with separate packages.
- `remora doctor` now also helps when a sysctl configuration file sets the docker host's
  `vm.watermark_scale_factor` but the current value is above 100 and higher than the file's, as it
  can be after many container starts. It shows the file's value and says how to get it back: run
  `sudo sysctl --system` on the docker host, or reboot it.

### Fixed

- After you wake a sleeping device, its shared gamepads and keyboards work again when they
  disconnect and reconnect. Until the next connect they stayed missing, also after the wake at
  login. Waking a device no longer reports that the on-screen keyboard will show while the
  device still has its hardware keyboard.
- Mirror recordings no longer lose the opening sound or have unplayable audio
  when the device sends sound before the first picture.
- With host encoding enabled, Remora could start a local container even when it
  could not create the frame socket directory, leaving the mirror without video.
  Remora now stops before starting or replacing the container and reports which
  directory it could not create.
- `remora transfer-apps`, `export-apks` and `import-apks` now stop on unknown or
  repeated options and extra names. A typo like `--dryrun` could start a real
  transfer. A missing or empty value for `--packages` now stops a transfer or
  export before it can copy every third-party app.
- Mirror recordings now keep the device's sound even when this computer has
  no working audio output.
- When a session has no sound, the phone app now says so and gives the computer's
  reason, instead of staying silent. The picture and controls go on.
- With wider fonts, the Apps table now shows the full account heading and the
  Image page fits the default window. Missing add-on paths wrap below the
  checkboxes, and build priority and job count sit above the two memory limits.
- Starting Remora's Linux guest twice at once, for example from the window and with
  `remora guest start`, no longer risks its disks and keys. The second start waits
  for the first and uses the guest it brought up. If the first start is still not
  done after five minutes, the second one stops and says so.
- Emptying `~/.cache` no longer stops a profile with Google Play from connecting. Remora
  keeps a receipt there for the Google Play image it built, and without it every connect
  failed, even to a running device. Remora now builds the image again from the pinned
  package, downloading the package again if needed. If the new image differs, `up`
  recreates the device on it and keeps its Android data.
- Settings of the target profile that change while the workspace transfers apps to it are
  now kept. Finishing the transfer could put the old values back, replace a window mode just
  chosen for one of the apps, or bring back a target you had renamed or deleted.
- `remora guest reset-system` no longer removes the system disk of Remora's Linux guest while a
  start is preparing or launching it. It now waits for that start, powers the guest down and then
  resets it. If the start is still not done after five minutes, or the guest cannot be stopped, it
  says so and changes nothing. It also reports an error when it cannot remove the old system disk
  or save the change, where it used to report success.
- An app from your Linux computer is no longer squashed above the phone's keyboard when little
  room is left for it, for example with the phone held sideways and the session size on Fast,
  or with a small Window setting. The app kept its old shape there. It now changes its layout
  to fit the room left, as it already did in larger views.
- Interrupted image and Google Play downloads no longer leave large partial files in the
  cache. The next download of the same kind also clears old partial files, including those
  left after a power cut.
- After a failed Magisk download or copy, Remora could use incomplete files to build the
  root add-on. It now removes those files and downloads Magisk again on the next try.
- A decimal video bit rate typed on the Viewer page, such as 2.5, is now saved as 2.5 Mbit/s.
  It was saved without its unit, so the mirror asked the device for 2 bits per second and
  nothing on screen said why. If a profile already has such a rate, click into the field and
  press Return once to save it correctly.
- Renaming a profile in the workspace no longer leaves its login service and watchers on the
  old name, which kept the device from starting at the next login without any warning. They are
  now removed, which puts the device to sleep if it was running from that service, and the
  workspace shows the `remora service` command that installs them again under the new name.
- A `video_bit_rate` that Remora cannot read, such as `30Mbps`, `2,5M` or `fast`, no longer makes
  the mirror ask the device for 0 bits per second. The mirror now uses the default of 30M, as it
  does when the setting is blank or a rate is zero, negative or too large, such as `3000M`. Write
  the rate as `30M`, `2.5M`, `800K` or `2500000`. The `remora mirror` command now stops with an
  error when its `--video-bit-rate` is such a value.
- `remora service` no longer says that all three units are installed when one could not be written
  or enabled, or when systemd could not be reached. It now reports what failed, lists only the units
  it installed and exits with an error.
- `remora service` no longer overwrites the login service or a watcher of another profile whose
  unit names are the same, such as `my phone` and `my-phone`, or `updater-x` and `x`. It now
  refuses, names the other profile and writes nothing.
- `remora service` now escapes `%`, `$`, `"` and `\` in a profile name, and a space in the path of
  the `remora` program. systemd misread the login service and watchers it wrote for these. If you
  already installed them, run `remora service <profile>` again to get the corrected ones.

## [2026.12.8] - 2026-12-26

### Added

- `remora doctor` now shows the docker host's `vm.watermark_scale_factor`. Starting Android
  containers can raise this kernel setting, and the host then keeps too much memory free, swaps
  and reports little available memory. If the value is above 100 and no sysctl configuration file
  sets it, the report says how to restore the Linux default: run
  `sudo sysctl vm.watermark_scale_factor=10` on the docker host, or reboot it. A later container
  start can raise it again. A file that sets the value with a wildcard, such as
  `vm.watermark_* = 125`, counts too, but a file that sysctl skips because another one of the same
  name replaces it does not.

### Changed

- The Play spoof add-on is now described by what it is for: signing in to Google Play, and
  installing and updating apps from it. Passing a Play Integrity check is no longer a goal, not even
  at the basic level, because on Android 13 and later that needs an attestation key issued by
  Google, which a Remora container does not have. Apps that check Play Integrity, as many banking
  and payment apps and some games do, are not expected to work. Updating an app from the Play Store
  has not been confirmed yet. What the add-on installs and does is unchanged.

### Fixed

- Short recordings with sound now keep the picture even if you close the mirror
  before the sound starts.
- The Image and Apps pages no longer scroll sideways at the default window size.
- Remora now sets the socket permissions Android apps need even when it reuses a running
  NVIDIA Venus render server. If it cannot create the socket directory, remove a stale
  socket or set permissions, it reports the error instead of saying the server is ready.
- A mirror window that loses its connection while starting up no longer keeps
  the device from going to auto-sleep.
- On hosts that don't report maximum CPU frequencies, Android now sees the host's CPU groups
  instead of an empty list. If Remora can't refresh the list, it keeps any previous copy and
  warns you without stopping deployment.
- Opening two windows at once after a crash could prevent one of them from connecting.
  Remora now cleans up old connections without closing a new one.
- After Android or adb restarts, a phone opening a profile through the link no longer
  connects to another profile that took over the same port.
- Opening two app windows at once could send one to the wrong profile. If both choose
  the same port, the second window now tries another instead of taking it over.
- When setting up guest graphics locally or remotely, Remora now stops on a
  generation error and keeps the previous `build.prop` instead of starting Android
  with an incomplete file. Cache paths with spaces or quotes work too.
- If the disk fills up while Remora checks the graphics library for Venus, it now
  shows the copy error instead of telling you to rebuild the image. Remora also
  warns you if Docker cannot remove the temporary container used for the check.
- Opening a second mirror window or refreshing the app list no longer interrupts a mirror
  connection while Remora is setting it up.
- Sleep now closes the device's window when its network address was assigned automatically,
  instead of leaving it open on a frozen picture.
- While waiting for Android to boot, Remora now limits how long each Docker or SSH
  check can take. It no longer mistakes an interrupted reply for a completed boot
  or a stopped container. If it never gets a boot status, it reports the error
  instead of saying Android was slow to boot.
- A brief Docker or SSH error during startup no longer makes Remora remove and
  recreate a good container or show the boot animation for one already running.
- Auto-sleep no longer pauses a device on the default timer after you rename or delete its profile.
- If a container cannot be started or removed, Remora now shows the original error
  instead of saying the container name is already in use.
- Auto-sleep no longer pauses a device in use after its IP address or port changes.
- Auto-sleep no longer pauses a device while its window is open over the direct
  connection Remora uses when the port forwarder is unreachable.
- After a failed or interrupted start, `remora status` no longer says the device is down
  when a Docker or SSH error prevents it from checking.
- Connect no longer hangs if Docker or SSH stalls while Remora checks for a previous
  successful boot or records one after the mirror opens.
- When you restore a saved Google check-in identity, Remora now tells you if any step fails.
  It leaves the identity untouched if it cannot stop Google Play services.
- Remora now reports failed or interrupted screenshots and keeps any earlier image
  at the same path intact.
- If Remora cannot read Android notifications during startup, it now shows Play Protect
  certification as unknown. An interrupted check leaves your saved checkin identity intact.
- On first boot, a stalled Docker, SSH or adb command can no longer leave the
  mirror waiting indefinitely for module setup. Connect now requires three
  successful checks in a row to confirm that adb has recovered.
- OpenSSH 10.1 and newer print a warning when a remote host has no post-quantum key exchange.
  Remora no longer takes that warning for an answer. The workspace warns you again when a remote
  build host is short of disk space. If Docker or SSH fails on a remote host, the workspace and
  `remora status` show the reason instead of the warning.
- If adb stalls or disconnects while Android starts, Connect retries within the boot
  time limit and reports when it cannot read the boot state.
- If a container stops during the data directory check for a remote deployment, Remora
  retries the failed inspection once so it can warn you if another container is still
  using that directory.
- For a remote device, `remora status` now reports whether the ADB forwarder and
  `adbd` are listening.
- `remora status` no longer reports a working SSH connection when the check fails.
  If a device check fails, it leaves out that detail and keeps the other results.
- After you renamed a shared folder or moved a companion app, Remora could keep the old
  folder or app mounted. It now recreates the container when you reconnect.
- Remora no longer blocks a profile with its own LAN address (macvlan) or asks you to take over
  just because another container uses the same adb port on the host.
- Remora now warns you when another container uses the same data directory, even when
  one path contains extra slashes or `./`.
- An image built without the mirror agent no longer carries a stale agent left in the shared
  source tree by an earlier build that had it.
- On Windows, when the Windows Hypervisor Platform is off but the processor's virtualization is
  known to be on, Remora no longer sends you to the PC's firmware settings. After a start with
  `guest_accel=tcg`, `remora guest diagnose` says that start did not need whichever of the two
  is off, instead of listing it as failed. If the last start failed, the report now goes by the
  accelerator of that start, even when it stopped before QEMU ran.
- Remora no longer reports that Android could not apply the wallpaper or accent, and no longer
  keeps retrying, when Android already has that accent colour stored in upper case.
- If you moved a monitor or chose another primary one after a phone session with this computer's
  apps had ended, stopping or restarting `remora-host-agent` could undo it. Once your monitors are
  back in place after a session, it now leaves them as you arrange them.
- Remora now stops before deployment if `proxy_type` is blank or unsupported, such as `Static` or
  `pac`. Before, the device started without the proxy and nothing said so. Use `proxy_type=static`
  with `proxy_host`, or `proxy_type=none`, or remove the key for Android's default.
- When a phone session with this computer's apps was refused because `kscreen-doctor` could not
  read the monitor layout, the phone could show an empty message, or one that broke off before the
  reason. It now always says why: `kscreen-doctor` is not installed, gave no answer within
  5 seconds, crashed, printed nothing, or stopped with an error message or exit code.
- On a desk whose language is not English, sound that starts later in an app the phone session did
  not launch itself, such as a browser that was already running, now also plays on the phone.
  Before, it could stay on the desk's speakers.
- When `parec` is not installed on this computer, or cannot be run, a phone session with its apps no
  longer goes without sound on both the phone and the computer. The sound now stays on the
  computer, and the phone is told that `parec` could not be started.
- Auto-sleep now works even if a mirror window stays open after losing its connection
  to the device.
- If creating the keys or disks of Remora's Linux guest fails, for example because the disk is full,
  Remora now removes the unfinished file, so the next start makes it again. Before, the next start
  could take that file as finished and fail for a reason that did not name the cause. A data disk or
  key that was already there is never removed.
- The phone now shows this computer's apps with the icons of the desktop's own icon theme when that
  theme came with a Plasma global theme. Before, it could show Breeze icons instead.
- The phone's list of this computer's apps no longer shows leftover menu entries of programs that
  are not installed. Before, such an app could stay in the list, for example because a folder in
  your home directory had the same name as the program.
- If Remora cannot save the full Venus `build.prop`, it now stops deployment and keeps
  the previous file instead of starting Android with an incomplete one.

## [2026.12.7] - 2026-12-23

### Added

- Remora Appearance can hide Android's taskbar on the home screen when you use a home app other
  than the built-in launcher. The taskbar still appears in apps. This needs the updated Android
  image.

### Fixed

- Remora now warns when another container is using a remote profile's data directory,
  even for paths like `~/remora-data`.
- Connect no longer assumes the device is ready when an adb state check fails
  or is interrupted. It keeps retrying.
- With another home app, Android's taskbar no longer disappears after a visit to Recents and
  stays hidden in the apps you open next. This needs the updated Android image.
- If Docker cannot provide a single usable device address, Remora now reports that
  automatic address discovery failed. If you're connecting through a local port,
  Remora keeps retrying that port.
- Connect now reports when it cannot read the device's state. It only suggests
  redeploying when Docker confirms the device is stopped or missing.
- `remora reset-data` now reports when it could not delete everything. It also
  clears files and folders whose names begin with two dots.
- `remora reset-data` now leaves your data untouched unless Docker confirms that
  the device is stopped or its container no longer exists.
- If Sleep cannot read the device's state, it now reports the problem and leaves
  the mirror open without trying to pause the device.
- The auto-sleep service (`remora auto-sleep`, installed by `remora service`) restarts itself on
  the new `remora` after an upgrade or a rebuild, at its next 30-second check, as the update
  watcher does. Before, it ran the old copy until it was restarted by hand. A replacement that
  cannot be started yet is retried at each check, and the running copy keeps watching meanwhile.
  The restart starts a fresh idle count, so the first freeze after it can come up to
  `auto_sleep_minutes` later.
- If SSH drops or Docker returns an incomplete reply, Smart Connect now says it could
  not read the device's state and leaves the running device alone.
- Remora now stops deployment if you enter several GPU modes, as in `gpu_mode=host,guest`.
  Saving other settings keeps the invalid value in the profile or defaults where you entered it.
- If Remora cannot remove a profile's settings, it now warns you and lists any service
  files and folders it already removed. The workspace stays on the current profile.
- On Windows, starting Remora's Linux guest now first checks that the Windows Hypervisor Platform
  and the processor's virtualization are on. If one is off, the start stops before making
  anything and says which one and how to turn it on, in `remora guest start` and on the Runners
  tab. Before, a PC without them failed later, at the QEMU step. `remora guest diagnose` lists
  both checks too.
- If you turn off input device sharing inherited from the defaults, saving other profile
  settings no longer turns it back on.
- If a bare deployment cannot create the profile's data directory or its shared base,
  Remora now names the path and stops before replacing the running instance.
- Editing another setting in the workspace no longer removes `backend=vm`. Remora still
  refuses to deploy the retired profile, and a profile that overrides a `vm` default with
  `remote` keeps that choice.
- Remote deployment now stops before checking the data directory if the SSH or Docker
  readiness check fails or times out, even if it printed `ok`.
- Remora now refuses to rename a profile to another saved profile's name, so both profiles
  keep their settings.
- On Windows, Remora's Linux guest now uses the Windows hypervisor's own interrupt controller.
  Before, every timer and every wake-up between CPUs went through QEMU, which held a *Full*
  phone session near 35 frames a second on a test PC. The same session now holds 60, with
  about a third of the delay. If the guest does not start this way, Remora says so and starts
  it the previous way.
- The software H.264 encoder on software-rendered guests now picks each frame's quality itself
  instead of using x264's bitrate modes. Encoding takes about a third less time at the same
  bitrate, and a picture that stops moving sharpens within a few frames. This needs the
  updated Android image.
- The phone app keeps the phone's screen at its fastest refresh rate during a session. Before,
  the screen settled at the stream's 60 Hz, where a frame that arrived a few milliseconds late
  was shown together with the next one: a Pixel 10 Pro XL showed 50 to 55 of every 60 frames,
  and now shows 59.
- On software-rendered Android guests, Full sessions release the display buffer before
  encoding and check for fresher input after a stall. The phone also requests low-latency
  Wi-Fi while the session is in front.
- Remora now checks the data directory layout correctly when the path contains spaces or other shell characters.
- The phone asks for Nearby devices access on Android 17 before connecting to a
  computer. If you decline, you can retry without scanning the code again.
- Android phone sessions now track both fingers through a drag, either release
  order, and a cancelled gesture. The agent also accepts older phones' touch events.
- Android 17 apps on software-rendered guests can draw directly with Skia Vulkan.
  When the display falls behind, Android's UI renderer can replace a waiting frame
  with a newer one so taps show up sooner at Full resolution.
- Android 17 software graphics can skip a second rendering pass for an opaque
  full-screen phone app. The headless desktop also avoids redrawing unused frames,
  and small guests leave more CPU time for the video encoder.
- On Windows guests that render Android in software, *Full* phone sessions can stream
  the phone's native resolution past the previous 2048-pixel limit. The lower-delay
  H.264 encoder requires the updated phone app and Android image.
- Phone sessions send the latest touch positions when the link falls behind. Android's
  software H.264 encoder skips stale frames, and resizing a session keeps the app awake.
  The new *Fast* session size limits the long side to 720 pixels for slower computers.
- Intel VA-API can open phone sessions at the requested size when the encoder needs to
  read the frame layout. Previously these sessions could shrink or fail to open.
- A session on a hardware encoder restarts its video once, just after the first picture,
  so that the display feeds the encoder directly. It then keeps 60 frames a second at the
  requested size. This needs the updated Android image.
- A window resize that arrives while the encoder is starting is no longer missed. Before,
  the video could stay at the previous size until the next resize.
- A video session no longer ends when the encoder takes too long to start or stop on a busy
  computer. Remora starts the encoder again at the same size, with a new encoder if the old
  one cannot be reset. Before, the session could end, or continue at a smaller size. This
  needs the updated Android image.
- `remora plan`, `remora check` and deployment now explain when CPU compatibility could not be checked.
- Mirroring a CPU-tuned build of the public Android 17 image now uses the same hardware
  H.265 and software H.264 encoders as the portable build, including with Google Play or add-ons.
- The phone app reuses launcher icons when you reopen a computer or Android profile,
  even after restarting the phone app.
- On a fresh Windows install, paired phones can now open the default Android profile
  started by `remora up` without first saving it in the desktop app.
- The phone link restores a lost ADB connection on the first app open after a guest restart.
- The phone app now displays decoded video frames as soon as they are ready, so a tap
  on a still screen no longer has to wait for another video packet.
- Fixed an Android 17 launcher crash when a delayed bubble update arrived after
  the taskbar was torn down during startup.
- `remora check --ssh-host` now checks CPU compatibility and the data directory on the
  same remote host you selected for readiness checks.
- A dropped SSH connection, failed image inspection or failed CPU check no longer causes
  Remora to refuse deployment because of a false CPU mismatch.
- Malformed CPU `flags` fields no longer cause Remora to reject a compatible image during deployment.
- App exports and transfers now stop with an error if Remora cannot list apps on the source
  device, even if it received a partial list.
- App transfers, previews and exports now reject partial APK lists when a lookup fails or times out.
- A failed app export no longer leaves a partial set of APKs for import. Any previous backup
  of that app stays intact.
- App transfers now stop if the ADB state check fails or times out, even if it printed `device`.
- Remora now refuses malformed read-only property overrides (`ro_overrides`) instead of passing
  on entries Android would silently ignore or misapply: an entry with no `=` (`secure`), with
  no name (`=1`), or with the full property name (`ro.secure=0`). Deploying, `remora plan`,
  `remora check` and the app's readiness panel name each such entry and how to write it.
- The Image page's description of the `no_lineage_sepolicy` source patch no longer says the
  LineageOS SELinux policy is unnecessary. SELinux is off only inside a container, so an
  installed system still needs that policy.
- A phone session that asks for an empty video encoder now still gets an encoder that works on
  the device, instead of one that may not start and leaves the session without video.
- `remora doctor` now shows the same "no bare-only GPU settings" row that `remora check` shows
  when a remote profile with `gpu_mode=host` asks for `venus=true`, `host_encode=true` or
  `host_decode=true`. Before, doctor's readiness section left it out, although `remora up` refuses
  such a profile.
- When the macvlan host route is refused because its address is already taken or its shape cannot
  be worked out, the connect hint now names the network's own interface, not the Wi-Fi card seen
  at login.
- Saving a profile that still says `backend=vm` (recording an app mode, or the workspace saving on
  exit) no longer rewrites it as a local profile. It keeps `backend=vm`, so `remora up` goes on
  refusing it with the migration instructions instead of deploying it on this machine with
  different defaults. Choosing `remote` for such a profile is still saved as `remote`.
- When a bare macvlan container cannot be reached, the shim command the failure message suggests
  now names every block the automatic shim routes, including the pool of automatic addresses, not
  only the container's own address.
- Containers on an existing macvlan network stay reachable from the host when, at login, the
  host's default route was on another subnet (Wi-Fi up before the wired NIC). The host shim used
  to take an address and route from that other subnet; a pool or shim address outside the
  network's own subnet is now derived from it instead.
- Saving a profile no longer copies a `gpu_mode` that Remora does not recognise from
  `[Defaults]` into that profile, so fixing the typo in `[Defaults]` fixes every profile again.
  A `gpu_mode` that Remora does not recognise in the profile itself is kept as you wrote it, so
  deployment still refuses it rather than quietly using a different mode.
- A `network_mode` written with spaces around it (for example `" macvlan "`) is now read as the
  mode it names, instead of silently deploying a bridged container. A blank `network_mode` means
  the default, bridge.
- A blank `video_bit_rate=` line in `remorarc` now falls back to the 30M default instead of
  sending a zero bit rate to the mirror.
- A `macvlan_subnet` Remora cannot read an address pool from, such as `192.168.0/24` or one
  smaller than a /28, no longer creates the network with an empty `--ip-range` or gives the host
  shim an empty route block.
- With `arch_variant` set, the "no pre-built image" message that `remora plan` and `remora up` show
  for an Android version without an image no longer ends in a stray CPU-variant suffix.
- A mirror option value containing a line break (`--start-app`, `--new-display`, `--video-codec`,
  `--video-encoder`, `--server-param`) is now left out of the session instead of being read by the
  device as extra options, such as turning video off.

## [2026.12.6] - 2026-12-19

### Added

- Android 17 profiles can follow your desktop wallpaper and accent color. Connect the profile,
  then use **Apps → Appearance → Install or update APK…** to install
  `Remora-2026.12.6-android-appearance.apk` from this release. Open
  [Remora Appearance](https://github.com/EtherAura/Remora/blob/v2026.12.6/docs/user/Android-Apps-on-the-Desktop.md#follow-your-desktop-appearance)
  in Android and turn on **Follow desktop wallpaper and accent**. Sync is optional and off by default.
- `remora guest diagnose` collects diagnostics for Remora's Linux guest in one file.
  It includes system and version information, startup checks, and recent QEMU and Linux console
  output. The command prints the path to `diagnose.txt` in the guest folder and leaves the
  guest running or stopped as it was. See [the Windows guide](https://github.com/EtherAura/Remora/blob/v2026.12.6/docs/user/Windows.md#the-guest).
- `remora guest status` and the Runners tab now show which startup step failed, why it failed
  and where to find logs. A successful start clears the failure. If the guest is running but
  Docker is unavailable, the Runners tab shows Docker's error separately.
- Linux builds can omit Qt WebEngine, which powers the embedded Reddit sign-in window.
  Configure with `-DREMORA_WEBENGINE=OFF` or use `USE=-webengine` on Gentoo, then sign in with
  `remora reddit-login --user <username> --cookie -`. The [default build](https://github.com/EtherAura/Remora/blob/v2026.12.6/docs/user/Requirements.md#to-build-remora-itself)
  still includes WebEngine.

#### Android and mirroring

- A busy host could cause Android to kill the launcher, leaving a black home screen with only
  the status bar. On supported cgroup v2 hosts, Android now measures memory pressure from its
  own apps and still responds to genuine low memory. **Redeploy the container** to apply this
  fix to an existing image. Reconnecting the mirror alone won't apply it.
- A slow app launch no longer starts the pinned encoder's five-second timeout before the
  first frame arrives. If the fallback encoder also stays silent for five seconds, Remora
  reports the failure even on a static screen. This fix requires an image built with the
  updated mirror agent. Android 17 image `20261219.180359` predates that change.
- The HEVC fallback on multi-GPU hosts respects `gpu_node` or `gpu_driver`. A pointer far outside
  the mirror window lands on the correct screen edge.
- Virtual displays use the right scale at exact size boundaries. Placement uses monitors with
  known widths and ignores unidentified KScreen modes when the current mode ID is missing.
- Remora finds older mirrors launched with empty display or title options. Long requests omit
  whole parameters beyond the 64 KiB limit so the mirror can still connect.
- Session audio ignores invalid client and process IDs instead of attributing playback to the
  wrong app. `--shortcut-mod` rejects empty terms such as `lctrl++lalt`.
- Boot animations play through the ending with tab-separated descriptors and keep their frames
  when a ZIP comment resembles an archive footer. Remora skips invalid repeat or pause counts
  and rejects truncated archive directories.

#### Windows and the Linux guest

- Windows Start menu shortcuts keep distinct names after shortening or case folding, including
  when a fallback name is taken. Long names keep complete characters, trailing dots and spaces
  are removed, and reserved names such as `nul.txt` and `COM¹` work.
- A failed or incomplete app listing preserves existing shortcuts. Failed icon renders and
  truncated copies keep cached icons. Apps with long names stay visible in Apps and their
  shortcuts are removed with the menu.
- Guest startup gives `ssh-keygen` and `qemu-img create` 60 seconds each to finish. A timeout
  identifies the tool and limit in the Runners tab and `remora guest start`.
- Windows installer builds reject missing or mismatched OpenSSL DLLs before packaging.

#### Apps and profiles

- Remora pins an app to its ARM build only after confirming it runs as arm64. A reinstall
  requires a successful check showing a different known ABI. The Apps page ignores malformed
  probe output and names the store responsible for an arm64 app's updates in the tooltip.
- App export and transfer ignore relative APK paths so preview counts and pulls agree.
  Link shortens long names at character boundaries.
- The host app list selects the first matching desktop in multi-desktop sessions and handles
  escaped carriage returns. The phone app list skips desktop filenames containing line breaks.
  Window placement preserves malformed byte escapes in launch unit names.
- Blank or invalid boolean and integer profile settings inherit defaults when available.
  Saving unrelated settings preserves an unknown GPU mode so preflight can flag it.
- Remora trims spaces around `backend`, `ssh_host` and `macvlan_ip`, preventing accidental local
  deployments and broken remote connections. A blank `macvlan_ip` lets Docker assign the address.
- LAN detection handles interface names with an `@` suffix, ignores labels on other interfaces
  and picks the correct default route even with very large or malformed metrics.
- Failed SSH or Docker probes no longer pass just because they printed `ok`. `remora doctor`
  flags unsupported remote GPU settings consistently with preflight. On Windows and FreeBSD,
  `remora check` with `backend=bare` checks ADB and explains that this backend requires Linux.

#### Image builds

- Overlay builds and image exports default to the selected build host's home directory unless
  the profile specifies paths. Default overlay tags preserve registry ports and repository
  paths and work with digest-pinned bases.
- Changing the Android version leaves custom refs such as `android17preview` intact.
  Rebuild hints quote checkout paths so they can be pasted into a shell.
- Source builds stop on remote staging errors or failed cleanup of temporary patch markers.
  They rebuild the builder image if its version label can't be verified and run a full sync
  when inputs changed after an interrupted incremental build.
- Only a `SKIP` file at the patch series root disables the series. Skipped series stay skipped
  even if stale patch files remain installed.

## [2026.12.5] - 2026-12-10

### Fixed

- The phone app declares Android 17's local network permission, so it keeps reaching the computer
  once it targets Android 17, where an app without it has its local network traffic dropped.
- `remora guest start` shows each step of starting Remora's Linux guest as it passes (guest files
  present, guest disks and keys ready, QEMU started with its pid, SSH reachable, Docker reachable,
  and on Windows the OpenSSH Client check first). A start that fails names the step it failed at,
  as in `guest start failed at step "SSH reachable": ...`, and exits non-zero. It no longer
  ends without saying why.

## [2026.12.4] - 2026-12-09

### Added

- The phone app opens this Windows PC's own apps, as it does a Linux PC's: everything in the Start
  menu's All apps, each on a screen of the phone's shape with its sound, and touch and keys from the
  phone. The installer adds the Virtual Display Driver, whose monitors are those screens and stay
  detached while no phone uses one ([Windows](docs/user/Windows.md#this-pcs-apps)). The picture
  comes from the GPU's encoder where the PC has one and from Windows' own otherwise, in H.264 when
  no H.265 encoder on the PC works. When the session ends the app's window is minimized on the
  desktop, and the next time the phone opens that app it takes the same window back.
- The phone app's session panel has a *Taskbar* setting, off by default: on, the app's screen shows
  the system's taskbar — Windows' taskbar, a Plasma panel, or an Android device's status and
  navigation bars — and the app fits above it. An Android app opened on the phone always had the
  status and navigation bars; on an image built with this version they show only when asked for,
  from the next time an app is opened ([Installation](docs/user/Installation.md#the-phone-app)).

### Fixed

- With the `magisk_root` add-on, apps and `adb shell` can use `su` again. Root worked only for
  Remora's own checks, which run as root: everyone else got "Cannot connect to daemon: Permission
  denied", so no app could ask for root. Connect rebuilds the add-on layer with the fix. Its root
  check now also asks as an ordinary user, so this can no longer pass unnoticed.
- A phone at its full size no longer gets an Android app cut off on its right side, on Windows
  and wherever the software H.264 encoder serves it: that encoder takes no side past 2048 pixels,
  and the picture was the display cropped to it. The link now asks for a display that fits, with
  its density scaled to match, so the app looks the same and nothing is cut off.
- The phone app can pair with a Windows PC. On Windows, `remora link pair`, `remora link serve` and
  the Phone page stopped at "the link's identity is made with the openssl command, which is not
  installed". With a key in place, every phone's connection still failed, because Windows' own TLS
  could not load it. Remora now makes its key itself and the installer carries OpenSSL 3.5.
- The pairing code is a QR code on every system: Remora draws it itself, so `qrencode` is no longer
  needed, and Windows, which has none, showed only the link.
- A phone gets a picture from Android on Windows, and from any profile whose image ranks its VA-API
  H.264 encoder first. The stream ended at once with "video encoder c2.remora.vaapi.avc.encoder",
  because the phone names no encoder and that one cannot start. The link now asks for the encoder
  Remora uses for the profile's own app windows.
- A pairing code made on Windows no longer starts with an address no phone can reach: an IPv6
  site-local one, named after the loopback interface.
- The phone app shows a picture on phones whose video decoder has no low-latency mode. It asked
  for one regardless, and a decoder that lacks it may refuse to start: on an LG V20 with Android
  11 every app closed as soon as it opened.
- On a phone older than Android 15 with a camera cutout, the app's screen now uses the whole
  phone screen. It stopped short of the cutout's band and was stretched to fit (on a Galaxy S20,
  74 pixels).
- The session panel scrolls when it is taller than the screen. With the phone on its side, its last
  items, *End session* among them, could not be reached.
- A profile's `ro_overrides` take effect on Android 17. Each entry reached Android as
  `ro.boot.ro.<key>`, which nothing reads, so none of them changed anything. It now sets
  `ro.<key>` itself, over the image's own value. The fix is in the image, so it needs a rebuilt
  one.
- On Intel and AMD graphics, connecting to Android no longer sometimes restarts it. Two buffer
  allocations at once could crash its graphics allocator, which took the whole interface down
  with it; connecting makes several at once. The fix had been written in November but never
  reached an image, because the component is built with Mesa and Mesa was not rebuilt. Image
  builds now build it from source every time. Images need to be rebuilt to pick up the fix.
- On Intel and AMD graphics, software video decoding works. The CPU could not read or write any
  buffer in a YUV format, so every software decoder produced nothing: video in a format the
  hardware decoders do not cover, and any app decoding into memory rather than onto the screen.
  On Intel, video the hardware decodes into memory has the right colours as well: the decoder
  writes each frame's colour straight after its brightness, and the frame told apps to look
  further on. Images need to be rebuilt to pick up the fix.
- On AMD graphics, video decoded in hardware is right. Each H.264 picture came out right only
  for its top strip, garbled below it, and H.265 not at all, because the decoder worked at its
  largest picture size whatever the video's own; an app decoding video into memory got an
  error instead. Images need to be rebuilt to pick up the fix.
- On AMD graphics, Android's hardware video encoders work: H.264 and H.265 encoding stopped
  at the first frame, so a mirror or a phone using them got no picture. Images need to be
  rebuilt to pick up the fix.

### Changed

- Building Remora from source needs OpenSSL 3's development files (`libssl-dev`, `openssl`,
  `dev-libs/openssl`).

### Security

- Apps inside Android can no longer use the mirror agent. It answered any process in the device,
  and with SELinux off in the container, any installed app could capture the screen, inject input
  or take over a mirror session's video with the agent's shell rights. It now answers only adb,
  which every Remora client goes through. The agent is part of the image, so existing images need
  to be rebuilt to pick up the fix.

## [2026.12.3] - 2026-12-08

### Changed

- New versions are published as prereleases. Each becomes the latest release once its Windows
  installer has passed a test under the Windows Hypervisor Platform: Linux guest started, Android
  booted, an app opened. The release carries that test's receipt and the one from GitHub's Windows
  runner.

### Fixed

- On NVIDIA with Venus, the first Connect after Android starts no longer fails with "the mirror
  exited immediately". While Android was booting, its apps could use up the card's Vulkan
  devices, so the host encoder could not get one. The encoder now opens one queue per family on
  NVIDIA instead of all of them, which takes a fifth of what it used to. Venus uses about one
  fewer device per Android app, and the encoder waits up to 30 seconds for a device. Run `remora
  venus-build` to get the Venus half.
- When the host encoder cannot get a Vulkan device, the error now says why. It reports how much
  video memory is free, and names the card's device limit when memory is not the problem. It no
  longer always blames memory.

## [2026.12.2] - 2026-12-05

### Fixed

- Fresh Windows installs start with an Android 17 runner. Connect downloads and verifies the
  official image when needed, then continues into Android.
- The Windows guest includes legacy SCP support for image setup and runner deployment
  ([#7](https://github.com/EtherAura/Remora/issues/7)).

## [2026.12.1] - 2026-12-05

### Fixed

- On Windows, retry a WHPX guest boot with XSAVE disabled when Linux panics during early CPU
  initialization. The startup log explains the retry. Packaged Linux helpers use baseline x86-64
  instructions so Android can still connect in that boot ([#7](https://github.com/EtherAura/Remora/issues/7)).

## [2026.12.0] - 2026-12-04

### Fixed

- On Windows, local runners query Remora's bundled Linux guest over its configured SSH connection.
  Before the guest starts, the runner shows **guest stopped**. Connect explains how to install
  OpenSSH Client if Windows cannot find it.
- FreeBSD packages can build while `qt6-webengine` is missing from the package catalog. These
  builds use manual Reddit sign-in.

## [2026.11.11] - 2026-11-28

### Fixed

- In the phone app preview, the *Light* session size no longer flickers on a computer whose screen
  is drawn by an NVIDIA GPU. One frame in three reached the phone black: of the three buffers KWin
  hands over for a small screen, one stayed black. A session smaller than 1600 pixels on its long
  side on such a computer now takes its frames through shared memory instead, which costs a copy
  of each frame; larger sessions, and other GPUs, are unchanged.
- In the phone app preview, an app whose window names no desktop file of its own, such as a
  program Wine runs, opens on the phone. It opened on the computer's own screen and stayed there,
  in front of whoever was working at it: `remora-host-agent` knew the app's windows only by the
  desktop file they name. It now also knows a window by its process, which runs in the unit the
  launch started the app in.
- In the phone app preview, an app that plays its sound through PipeWire itself, such as VLC 4,
  plays it on the phone. Its sound stayed on the computer's speakers: such an app ignores the
  setting that points a launched app at the session's own output, and `remora-host-agent` found
  the session's other streams by a process id that PipeWire's own streams do not carry. It now
  finds that process through the stream's client, and moves the stream as it starts.

## [2026.11.10] - 2026-11-25

### Added

- Each release carries the phone app preview, `Remora-<version>-android-phone.apk`, for Android 10
  and later. Every release's APK is signed with the same key, so a newer one installs over an older
  one; the key's certificate is pinned in `phone/release-cert.sha256` and printed in the
  Installation guide. A copy built with `phone/build.sh`, signed with your own debug key, has to be
  uninstalled first. `phone/build.sh` also builds from an Android SDK now, not only from an Android
  source tree.
- In the phone app preview, this computer's apps are used with a pointer, as desktop apps expect:
  it goes where the finger is, a tap clicks, a long press is the secondary click, one finger
  dragged holds the button (selecting text, moving a slider), and two fingers scroll. Android's
  apps keep touch. *Input* in a session's controls switches between the two, kept per source.
- In the phone app preview, *Window* in a session's controls sizes this computer's app on the
  phone: full screen, or 90, 75, 60 or 50% of it, centred. *Fit* says which sides: *Stretch*
  shrinks both, *Width* keeps the screen's full width and shrinks the height, *Height* the other
  way about. Both are kept per app.
- In the phone app preview, *Bypass desktop* in a session's controls, on by default, keeps this
  computer's desktop out of the phone's screen: the app fills a screen of its own, maximized, with
  no wallpaper around it, and tiling scripts such as Krohnkite leave it alone, so *Window* sizes
  it even where one runs. Off, the phone's screen is a desktop like the computer's own: the app
  has its title bar, the wallpaper shows around it, and the tiling scripts arrange it. Kept per
  computer.
- In the phone app preview, *Desk* in a session's controls sets whether the phone's screen
  extends this computer's desk, as it always has, or stands apart from it, where the desk's
  pointer and windows cannot cross onto it. When the phone's pointer has taken the desk's pointer
  there, it goes back to where it was once the phone stops pointing. Kept per computer.
- In the phone app preview, a profile's Android apps are listed with their own icons. The image's
  agent draws an app's launcher icon for the phone, as `remora-host-agent` does for this
  computer's apps; an image from before this release still shows each app's initial.
- On the Android 17 image, LineageOS's System profiles, Trust and LiveDisplay settings work.
  Settings already listed them, but nothing ran behind them, so System profiles and Trust stopped
  LineageParts and LiveDisplay offered nothing. Trust shows the SELinux, security patch and
  encryption status. Its warnings start off, since a container fails its SELinux and
  signing-key checks by design. LiveDisplay offers reading mode and color calibration. *System,
  Buttons* has the power menu editor, which picks what the power menu offers. Charging control
  stays out: a container has no charger for it to control.
- `remora status` says how the device's last `remora up` ended, so a device that did not come up
  at login no longer fails in silence. Its new `last_up` field holds the time, the result, the
  exit code and the step that failed. While the device is down after a failed or unfinished run,
  a warning under the JSON names that step and gives the `journalctl` command for the login
  service's log. The record holds nothing `remora up` printed, only those four facts, and
  survives a reboot.

### Changed

- The Android 17 image is built on LineageOS 24.0 as LineageOS now ships it, since LineageOS has
  brought its own work over to 24.0. Settings, the launcher, LineageParts and the Lineage apps are
  LineageOS's own 24.0 versions, where the image used to carry Remora's copies of the 23.2 ones.
  A few Settings options that LineageOS has not brought to 24.0 yet are missing until it does,
  among them the LiveDisplay profile choice and the full-screen option for apps made before
  Android 8. The weekly image picks them up as they arrive.
- `remora-host-agent` counts a session at what it was measured to take from the GPU, not a 4K
  encoder's worth, and keeps 1.3 GiB free for the computer's monitors instead of 1 GiB: a mode set
  failed with about that much free and left a monitor dark. A Light session from the phone needs
  about 1.6 GB free to start instead of 1.7, a full-size one about 1.9. `serve --vram-reserve auto`
  keeps twice the lit monitors' screen buffers free instead, which is less and closer to that edge.

### Fixed

- **Keys typed on the phone no longer land in the computer's own windows.** When someone at the
  computer clicked into another window, `remora-host-agent` took focus back for the phone's app at
  the phone's next key, taking it from the person working there, and the keys sent in that moment
  were typed into their window. Now the phone's keys go only to a window on the phone's screen;
  otherwise they are not typed, and the phone says so. Tapping the app gives it the keyboard back.
- In the phone app preview, an app opened from the phone stays on the phone's screen when a
  tiling script such as Krohnkite runs. Its window could stay on the computer's own screen,
  tiled there among the windows of whoever was working at it: `remora-host-agent` placed the
  window when KWin first focused it, a moment before KWin announced it, and the move did not
  take. When it did reach the phone, the tiling script, told of the window only after it was
  maximized, held it to a tile, with the desktop showing around it. Now the window is placed once
  KWin has announced it, and maximized again when a tiling script has tiled it.
- In the phone app preview, a session's controls open as a card beside their handle. The panel
  stretched across the whole screen and covered the handle, worst with the phone sideways.
- **A release update no longer keeps every release before it.** Each update through `remora
  images fetch`, the workspace's Official downloads or Android's *Download and apply* kept the
  image it replaced, its rollback tag and the Google Play layer installed over it, about 3 GB a
  release that nothing removed. Now an update removes the release before the one it replaced,
  with that Play layer, so two stay: the current release and the one `images rollback`
  restores. An image a container uses, an image another kept image is built on, and an image
  with a tag of yours are never removed, and when an update cannot tell, it removes nothing.
- `remora-host-agent` keeps an app on the phone when the computer switches to another KDE
  activity. The app's window stayed on the activity it opened on, so the switch took it off the
  phone, which showed the empty desktop until a key from the phone brought the window back and,
  with it, switched the computer's activity back. While the app is on the phone its window is on
  every activity, and it gets its own activities back afterwards.
- Scrolling sideways in the mirror window scrolls an Android app the way the wheel or the touchpad
  went. It went the opposite way: the mirror sent Qt's sideways direction, which is the reverse
  of Android's, and `remora-host-agent` reversed it back, so only this computer's own apps were
  right.
- Opening Settings > Display on the Android 17 image no longer crashes LineageParts. Settings
  asks it for the LiveDisplay color profile's summary there, and while LiveDisplay did not run,
  each visit stopped the app in the background.
- Color settings show in the mirror: Night Light, Accessibility's color inversion and color
  correction, and LiveDisplay's reading mode and color calibration. Android drew them only on the
  container's own screen, which nobody sees, and left the mirror unchanged.
- *System updates* on the device shows how a new public release is coming along: how much has
  downloaded, then the check and the import. It says the device is restarting only once the new
  image is on the host. Before, it kept the offer on screen and said the host was recreating the
  device for the whole download, so a slow download looked like a hang. Images from this release
  on show the steps when the host runs this Remora.
- `remora status` reports a device that Sleep froze as asleep (`"asleep": true`, with
  `"running": false`), on this computer and on a remote host. It said running with no boot,
  renderer or adb readings, because docker refuses every command to a frozen container.
  `remora up` or Connect wakes it, as before.
- With Play spoofing on, ReZygisk's monitor keeps its control socket. At every start, ReZygisk's
  own boot script or Remora's start of the injector deleted it, so `zygisk-ptrace64 ctl` could not
  reach the monitor, and the status the monitor writes when its state changes never reached the
  module's description in Magisk. Remora also no longer starts a second monitor beside a running
  one.

### Security

- The Windows package bundles FFmpeg's 9.0 branch instead of 8.1. FFmpeg 8.1 has no fix for a
  heap overflow in D3D11VA HEVC decoding (CVE-2026-125239), which the Windows mirror uses, nor
  for the NVDEC use-after-free (CVE-2026-125265) on its CUDA path; 9.0 has both. On Linux, Remora
  uses the distribution's FFmpeg, where 9.1 carries these fixes and the VA-API memory leak's
  (CVE-2026-125252); `remora-frame-decoder` (`host_decode`), which decodes the guest's apps' video
  through VA-API, is the part that leak reaches.
- The user guide names the kernels with October 2026's binder fixes (CVE-2026-98776,
  CVE-2026-98777, CVE-2026-98778) under *Deploy Targets*: the docker host's kernel runs every
  device's binder.

## [2026.11.9] - 2026-11-22

### Added

- A preview of `remora-host-agent`, the half of the coming phone app that shows this computer's
  own Linux apps (KDE Plasma 6 only). `remora-host-agent serve` offers each app on a virtual
  screen of the asking device's size and density, launched the way the desktop launches it,
  streamed through the hardware encoder and driven by that device's touch, mouse and keyboard.
  Keys typed on the device go only to its app: when a window on the desk has keyboard focus, the
  app's window gets it back first, and keys it cannot deliver there are dropped. Text typed on
  the device arrives as typed — capitals, accented letters and symbols included — also on a desk
  running Plasma's input method, which used to turn "Hello" into "hEllo" and drop "ä" and "€".
  The physical monitors are kept where they are while the virtual screen exists, mirrored ones
  included, and a session is refused when the GPU driving them has too little memory left for
  them (`serve --vram-reserve`, 1 GiB by default). An app that is
  already open — a single-instance one answers a launch with the window it has — moves to the
  phone and goes back as it was afterwards, where it was and minimized or maximized again if it
  had been; a window opened for the phone is minimized, not closed, when the phone leaves. An app
  whose window cannot be as small as the phone's screen, such as Elisa, gets that screen laid out
  at the largest scale it fits, rather than staying on the desk. A rotated phone or a resized
  window gets the app reflowed to the new shape rather than stretched, and the device can ask for
  a new density without leaving the app. The app's sound plays on the asking device
  instead of this computer's speakers, and only that app's; an app the agent starts plays there
  from its first sound, and one that was already running moves there as each sound begins. The
  clipboard follows in both directions, app
  icons come from the desktop's icon theme, and a desk that was locked when the phone arrived is
  locked again when it leaves. `systemctl --user enable --now remora-host-agent.service` keeps the
  agent running with the session.
  `remora mirror --agent-socket` connects to it, which is the way to try it before the phone app
  exists. The design is [docs/PHONE_APP.md](docs/PHONE_APP.md).
- A preview of `remora link`, the coming phone app's way in. `remora link pair` shows a one-time
  code, as a link and a QR code (at error-correction level M, which a phone held at an angle to
  the screen still reads), and `remora link serve` lets a phone that used it reach this
  computer's apps and every running profile's Android, over TLS with both ends pinned by
  certificate. `remora link devices` lists the paired phones and `remora link forget` unpairs one.
  The workspace's new Phone page does the same: it shows the QR code, starts the link and forgets
  a phone. The format is [docs/LINK_PROTOCOL.md](docs/LINK_PROTOCOL.md).
- A first build of the phone app itself (`phone/`, built by `phone/build.sh` against an Android
  source tree): pair by scanning the code from inside the app, which asks for the camera once and
  reads the code with its own decoder, or by pasting the link; then open any of this computer's
  apps or a running profile's Android apps on the phone, at its own size or, to spare the
  computer's GPU and the network, at a lighter one (*Session size*). A handle on the screen's
  edge, which can be dragged anywhere along either side, opens a session's controls: the
  keyboard, *Paste from phone*, the session size, the app's scale (50 to 150% of the phone's own
  density, kept per source) and *End session*. A session stays open while the phone's screen is
  off or another app is in front, its sound still playing, and the app's notification leads back
  to it; after five minutes away it ends, since it holds a virtual screen and an encoder on the
  computer, and coming back opens the app again. An Android image from before this release keeps
  the density a session began with. See [phone/README.md](phone/README.md).
- `remora check` and the workspace's readiness list name the target docker daemon's image store
  (the local daemon for bare, the ssh host's for remote) once that daemon answers: the
  containerd snapshotter, a classic graph driver such as overlay2, or "not reported" when the
  query fails, takes longer than a few seconds, or gives an answer Remora does not recognise. The
  row is informational and never blocks a deploy; `status` and a deploy do not ask.

### Changed

- The ready-made Android 17 image is rebuilt every week from the newest LineageOS sources and
  published when anything in it has changed, so *System updates* offers the latest Android security
  fixes. Each release records its security patch level and the exact source manifest it was built
  from.

### Fixed

- H.264 from the host encoder works on NVIDIA again. With driver 620 the Vulkan H.264 encoder
  failed on the first frame at every size and the encoder exited, which ended any mirror or phone
  session asking for H.264; a plain H.264 request now uses NVENC on NVIDIA, as H.265 already did.
- When a mirrored display changes size, the encoder keeps the new display's buffers and encodes
  its first frame at once. It used to discard them along with the old ones and wait for the
  next frame to bring them back, which a still screen never sends. In the phone app preview,
  opening the keyboard over one of this computer's apps could leave the phone black until
  something on the screen changed.
- The mirror's encoder no longer shows the wrong frame, or crashes as it stops, after the screen
  has sat still for a minute and then changes. Its cleanup of idle buffers left a stale pointer
  behind, so a new buffer could be encoded from another buffer's memory and one frame was freed
  twice. The encoder could then also report the GPU out of memory when it was not, and continue
  at a lower resolution.
- The update watcher (`remora update-watch`, the service behind the in-Android updater) restarts
  itself on the new `remora` when an upgrade replaces the program file, at its next 15-second pass,
  instead of running the old copy until it was restarted by hand. An update already being applied
  finishes first. A replacement that cannot be started yet is retried at each pass, and the
  running copy keeps serving meanwhile.
- An Apply tapped in Android for a new public release is no longer lost when the watcher has just
  started (after a login, a restart or an upgrade) and its first look at the release catalog
  fails. It used to restart the device on the image it already ran and forget the request; it now
  keeps the request until the catalog answers, then installs the release.
- New Android images keep ADB replies moving when traffic backs up in the other direction,
  reducing stalls during mirroring and interactive input.
- Android source builds use the headless composer's periodic display signals to estimate
  refresh timing.
- An instance with its own LAN address (`network_mode=macvlan`) on a machine with both a wired and
  a Wi-Fi connection no longer fails to connect when it starts at login. Remora built the host-side
  shim interface on whichever connection had a default route at that moment, often the Wi-Fi while
  the wired link was still coming up, and could not reach the device from there. The shim now
  follows the docker network the container is on.
- With Play spoofing on, the ReZygisk module's description no longer gathers one more status line
  every time the device starts: each start now begins from the module's original description in
  the image, so only the current status shows.
- The Runners page shows a device that Sleep froze as **asleep**. It said running, because
  `docker ps` lists a paused container too.
- Converting a mirror frame to an image (`--shot`, and the window's fallback drawing) refuses a
  frame whose width or height is zero or negative and gives no image, instead of handing that
  size to the colour converter.

### Security

- Android 16 and 17 source image builds apply the upstream fix for CVE-2026-58868 in
  `FrameDecoder`. Existing images need to be rebuilt to pick up the fix.

## [2026.11.8] - 2026-11-20

### Added

- Native FreeBSD 15 amd64 package for the desktop app and CLI. Connect to a Linux Docker host over
  SSH to run Android. The package includes the container helpers and installs ADB with its other
  runtime dependencies.

## [2026.11.6] - 2026-11-19

### Changed

- **The Windows installer no longer carries a second copy of FFmpeg.** Qt's FFmpeg media backend
  brought FFmpeg 7 along beside the FFmpeg 8 Remora decodes with, though Remora uses Qt
  Multimedia only to play sound, which Qt's native Windows backend does as well. That backend
  alone now ships: the download is 7 MB smaller, and the installed program 21 MB.

## [2026.11.5] - 2026-11-18

### Added

- **Remora for Windows, as a preview: every release now carries a Windows installer**,
  `Remora-<version>-windows-x64-setup.exe`, for 64-bit Windows 10 and 11. Android runs in a small
  Linux guest Remora manages itself, on the Windows Hypervisor Platform, which the installer turns
  on. No WSL and no virtual machine software of your own. Rendering is software (SwiftShader).
  The installer is not code-signed, so Windows SmartScreen asks before the first run; its build
  provenance is attested like the Linux packages
  (`gh attestation verify <file> --repo EtherAura/Remora`). It has been tested in virtual machines,
  not yet on a range of PCs. See the [Windows](https://github.com/EtherAura/Remora/wiki/Windows)
  page.

- **A Start-menu folder per profile on Windows.** Windows now gets in the Start menu the folder
  Linux gets in the application menu: one entry per Android app under the app's own icon, plus
  the mirror, desktop and PIP entries. It is refreshed after each connect and by `remora apps`.
  `desktop_menu` is now on by default on Windows too. An app's window shows the app's name and
  icon on the taskbar, and the Apps page lists the apps on Windows as well. Remora changes only
  the shortcuts it wrote, so anything else in a Start-menu folder that shares a profile's name is
  left alone.

- **`remora apps --remove-all`** removes every profile's menu folder, including those of profiles
  that no longer exist. The Windows uninstaller runs it.

### Changed

- **`guest_accel=tcg` is described as what it is: for testing only.** Under emulation Android
  boots and the Start-menu folder is written, but the device cannot encode its screen fast enough
  for the mirror to show it. The message shown when the Windows Hypervisor Platform is missing,
  and the Windows page, say so instead of calling it slow.

- **The Windows installer stops Remora's guest and adb's server before it installs or
  uninstalls.** A running guest held QEMU's files open, and the adb server Remora starts, which
  keeps running after Remora exits, held adb's. An update could not replace them and an uninstall
  left them behind.

### Fixed

- **Remora's Windows guest shuts down properly, Android included.** Its docker is started by
  init, so nothing in the guest's shutdown stopped Android or docker. Android was killed mid-write,
  the data disk stayed in use, and the power-down hung until Remora told QEMU to quit after 60 s
  (240 s under emulation): every `remora guest stop`, and every installer update, cut the power.
  The guest now asks Android to power off (about a second), then stops docker and unmounts its
  disks: a stop with Android running takes 6 s instead of a minute. Install the new version for
  its guest image.

- **Restarting or shutting down Windows no longer cuts the power to Remora's guest.** QEMU has no
  window, so Windows ended it within seconds of a restart: the last seconds of what Android wrote
  were lost, and both guest disks needed journal recovery at the next boot. Remora now keeps a
  small hidden helper beside the guest that powers it down first. If that takes more than a few
  seconds, Windows says "Stopping Android, so that nothing it is saving is lost" while it waits,
  with the usual choice to restart anyway. Windows holds only a shutdown started in your own
  session; one started from elsewhere (`shutdown /r` over ssh) still cuts the guest off.

- **A mirror that fails while the boot animation is showing exits.** It used to hang on its way
  out, so it stayed running after the error, and a request to stop it was ignored as well.

- **The boot animation stops for good once the mirror shows the device.** On a first connect the
  animation can arrive after live video has started, and it then started playing again behind
  the mirror with nothing to show, ticking 60 times a second for as long as the mirror ran.

- **An empty CPU flags line no longer refuses a tuned image.** When the probe read a `flags`
  line with nothing after its colon, preflight reported every flag the image's arch variant needs
  as missing, telling you the CPU lacked `avx2` when nothing about it had been read. Such a line
  now counts as not knowing, which never refuses; a CPU that really lacks the flags is still
  refused.

- **On Windows a mirror's log holds its own warnings.** Without a console, Qt sends its messages
  to the debugger rather than to the log a detached mirror writes, so the reasons a mirror gave
  for falling back or failing, such as which hardware decoder it used, never reached its log.
  Remora now sends them to the log on Windows.

- **D3D11VA decoding tries every graphics adapter, not only Windows' default.** The adapter that
  can decode video is not always the default one: a display-only or remote-desktop adapter can be
  the default with a working GPU beside it, and the mirror then decoded in software. It now tries
  the default adapter and then the others in turn.

- **A first menu waits for a device that has only just booted.** Right after a slow boot the
  device can list no apps for a few seconds, and a menu that did not exist yet was then reported
  as failed instead of written. It is now retried for a while first, as a refresh of an existing
  menu already was, on Linux and Windows alike.

- **The menu folder is written for a profile that has no section of its own.** `remora up`
  with no profile runs the active one even when `remorarc` has no section for it, as on a fresh
  install, but the menu refresh it starts afterwards asked for that profile by name and was
  refused, so the folder never appeared. The refresh now picks the active profile the same way.

- **A profile pinned to a local image built on one of Remora's keeps that image's hardware
  encoder.** Remora decides what an image can do, such as encode HEVC in hardware, carry the
  mirror agent or carry the updater, from the list of images it builds. A local image built on
  one of them was on no list: a layer from `remora build`, an add-on layer, or one made by hand.
  Pinned with `image_tag`, it counted as carrying nothing. The Viewer page greyed out h265 and
  switched the page to h264, and Connect offered h264 instead. Remora now asks the docker host
  which of its images such an image was built on, from the labels its own layers carry or else
  from the image's layers, and answers as that image does. `remora plan` names it. Labels that
  name the image itself are ignored, under any of its tags: a local image tagged like one of
  Remora's no longer takes that image's capabilities from its name alone, and is judged by its
  layers instead.

- **An Android shutdown can no longer hit the docker host.** When a shutdown goes wrong, Android's
  init writes to the kernel's sysrq trigger: it tells every process to stop or kills it, remounts
  every filesystem read-only and finally crashes the kernel. That trigger is the host's, not the
  container's, so on a bare Linux host this would end the whole desktop session. It was seen
  happening in Remora's own Windows guest. Every container now masks the trigger at boot, through
  the init file each deploy mounts, so the next deploy protects existing images without a
  rebuild.

- **A container that stops while Android boots is reported at once.** The boot wait kept polling
  a container that had already exited until its time ran out, which is half an hour on Remora's
  emulated Windows guest. It now stops as soon as the container is gone and says why: when the
  exit code shows that Android asked to reboot or power off, it says that.

- **Remora for Windows deploys whatever folder it is started from.** It looked for adb on `PATH`
  and in the working directory only, so it refused to deploy ("adb not found") unless it had been
  started from its own folder, though the package carries adb beside it. Remora's own folder now
  comes first on `PATH` for everything it starts, so its adb is always the one used, rather than
  another adb that happens to be on `PATH`.

- **Remora for Windows has its icon.** `remora.exe`, `remora-gui.exe`, the installer, its
  Start-menu entry and every window carry Remora's icon. Before this, Explorer and the taskbar
  showed a blank program icon. The windows used the white icon made for a dark Linux theme, which
  is invisible on Windows' light default. The Windows icon is the dark silhouette with a light
  outline, so it shows on a light Start menu and on a dark taskbar. `tools/windows-icon.sh`
  makes it from the SVG.

- **The Apps and Settings pages have their sidebar icons on Windows.** Qt draws Windows icons from
  the system icon font, which has no icon under any name those two pages asked for. They are now
  drawn from the same font.

- **A hand-written comma-separated `shortcut_mod` is kept.** A remorarc line such as
  `shortcut_mod=lctrl,lalt`, written without quotes, used to be read as empty, so the mirror fell
  back to its default shortcut modifiers. It now reaches the mirror as written, the way `key_bind`
  already did.

- **The Gentoo ebuild asks for glibc's static library at build time.** Two helpers that run
  inside the container are linked statically, and Gentoo's glibc installs `libc.a` only with
  `USE=static-libs`, so with that flag off the build stopped at configure. The ebuild now
  depends on `sys-libs/glibc[static-libs]` for the build only.

## [2026.11.4] - 2026-11-17

### Added

- **Hardware video decode in the Windows client.** The mirror decodes with D3D11VA, which every
  Windows GPU driver provides, so AMD and Intel machines no longer fall back to software.
  `--hwdec=auto` tries NVIDIA's CUDA first and D3D11VA second, and `--hwdec=d3d11va` asks for it
  directly. When the GPU cannot decode the stream, the mirror says so once and decodes in software.
  It has not yet been tested on a Windows machine with a GPU.

- **The Windows client works against a Linux docker host too.** On Windows, the image library,
  prune, push, fetch, the official catalog, `images`, `play-install` and the add-on layer use the
  profile's docker host when no other host is given. Source builds need an explicit `source_host`
  and say so when it is missing.

- **Explicit support for private images managed by Magisk's built-in Zygisk.** Reconnect
  verifies their root and native companion instead of replacing their modules with ReZygisk.
  An opt-in source patch documents the Android 17 container build validated with Shamiko 0.7.5.
  Shamiko 1.2.5 remains unsupported on this container.

- **Root on the official image without a source build.** `magisk_root` can now be layered onto an
  existing image, the official `remora24:x86_64-public` included, the way `gapps` and
  `widevine_l3` already could: `remora recipe --base <image>` prints the layer and `remora build
  --base <image>` builds it from the Magisk v30.7 payload that `vendor/fetch-payloads.sh magisk`
  downloads. Before this, Remora said root needed a full source rebuild. Every layer Remora builds
  is now labelled as not a public release, so a layered image can no longer carry the official
  image's public label.

- **ARM apps on the official image without a source build.** `arm_translate` can be layered onto an
  existing image too. `vendor/source-build/stage-arm-layer.sh` stages the translator payload, which
  you supply, patches it exactly as a source build does, and adds the properties that turn the
  bridge on and advertise `arm64-v8a`. `remora build --base remora24:x86_64-public` then builds the
  layer, alone or with root. Apps that ship only arm64 code, which the official image refuses to
  install, can then install and run translated.

- **Add-ons as a profile option.** The Image page's **Active image** card has an **Add-ons** row:
  **Root (Magisk)**, **ARM app translation** and **Widevine L3**, saved as `addons=` in the
  profile. Each Connect builds or reuses a private `remora-local:addons-` layer over the image the
  profile deploys, or over its Google Play layer, on the profile's Docker host, so the add-ons
  follow an image update without a manual build. Magisk is downloaded the first time, hash-checked;
  the ARM translation and Widevine payloads are yours to supply, in
  `~/.local/share/remora/payloads/`. `remora plan` names the add-ons, the in-Android updater
  compares the image under the layer, and the Built images card nests each layer under the image
  it was built over. `vendor/fetch-payloads.sh` takes `REMORA_PAYLOAD_DIR` to stage a payload
  outside the vendor tree.

- **Play spoof and Shamiko as add-ons.** The Add-ons row also offers **Play spoof**, the stack that
  presents Pixel device properties inside Play services, and **Shamiko**, which hides
  Magisk's changes from apps on the DenyList. Both are layered over the image like the other
  add-ons, so the official image gets them without a source build, and ticking Play spoof turns on
  the `play_spoof` setting too. Play spoof needs Root and Shamiko needs both; the page offers each
  only once what it needs is ticked. With ARM translation, the Play spoof layer also carries the
  module that keeps TikTok and Amazon running under translation. The binaries are yours to supply
  in `~/.local/share/remora/payloads/zygisk_pif`. `vendor/source-build/stage-spoof-layer.sh`
  stages the same layer for `remora build --base`.

- **Remora for Windows, without a second machine (early).** Windows has no Linux kernel to run
  Android on, so Remora for Windows runs its own small Linux guest: Alpine with a kernel Remora
  builds, under the QEMU it ships, on the Windows Hypervisor Platform. A profile with no `ssh_host`
  deploys into it over the same path a remote docker host takes, and `remora guest
  status|start|stop|reset-system` shows and controls it. Its data disk keeps every image and Android
  `/data` across updates. Settings: `guest_memory_mb`, `guest_cpus`, `guest_accel`. The client
  cross-compiles with llvm-mingw (`tools/windows-sdk.sh`, `cmake/windows-llvm-mingw.cmake`) and
  `tools/windows-stage.sh` stages the folder a PC runs: `remora-gui.exe` opens the workspace with no
  console window, and `remora.exe` is the command line. `tools/windows-installer.sh` builds
  `remora-setup.exe`, which also turns on the Windows Hypervisor Platform. Nothing is published yet,
  and the hypervisor path has not been run on a real Windows PC. [Windows](docs/user/Windows.md) has
  the details.

### Changed

- **NVIDIA Venus, `host_encode` and `host_decode` are `bare` only.** Their helpers run on the
  machine running Remora, and a `remote` deploy used to start them there, beside a container that
  was somewhere else. On `remote`, automatic Venus now stays off. A remote profile with
  `gpu_mode=host` that sets `venus=true`, `host_encode=true` or `host_decode=true` is refused before
  anything is created: `up` names the setting, `check` reports it as a required row, and `plan`
  prints a `DEPLOY WILL REFUSE` line.

- **A remote profile's data directory stays a path on the docker host.** A `~` typed into the
  data-directory field is no longer expanded with this machine's home unless the profile is `bare`.
  The folder picker is greyed out for remote profiles.

- **The Reddit sign-in no longer needs `sqlite3` on the host.** Android's account databases are
  edited with Qt's own SQLite driver, and the session cookie appears in no command line. Debian
  and Ubuntu builds need `libqt6sql6-sqlite`.

### Fixed

- **Remora finds its mirror windows by a registry, not `pgrep`.** Each mirror window registers
  itself, and Remora finds, replaces, closes and counts mirrors from that list. On Windows a
  reconnect now replaces the previous mirror instead of opening a second one beside it, **Stop**
  closes the windows, the PIP toggle closes as well as opens, and `auto_sleep_minutes` no longer
  freezes a device that is being watched.

- **The PIP toggle closes only its own profile's PIP.** Toggling a profile whose name is the start
  of another's ("A" and "A 2") used to close the other profile's PIP. Window lookups now match
  profile names and device addresses exactly.

- **A stale mirror that ignores the request to close is killed** before a deploy's boot splash
  opens, before a reconnect and before `remora sleep`, instead of staying open beside the new
  window.

- **`remora check` and the workspace readiness no longer report adb missing on Windows.** A bare
  profile there resolves to Remora's own guest, and the local docker rows are not asked of a
  machine that has no local docker.

- **Screenshots, the boot animation, Alt+D and the lit-screen wait need no local shell.** The mirror
  unpacks `bootanimation.zip` itself, so `unzip` is no longer needed for it, and a deploy on Windows
  no longer spends 60 s on the lit-screen wait.

- **`remora shell`, `logcat`, `prop` and `install` on Windows wait for adb and return its exit
  code.** Arguments with spaces reach adb intact, and the prompt no longer comes back while adb is
  still running.

- **Profiles can be deleted on Windows, and on Linux without systemd.** With no `systemctl` there
  are no services to disable, so Delete profile removes the profile instead of keeping it.

- **Linux desktop features say they are unavailable on Windows instead of failing.** The
  application-menu refresh is skipped with a reason and `desktop_menu` defaults to off there;
  `remora service` refuses and writes nothing; the input-device pickers and *Open device storage*
  explain what to do instead. The window icon shows on Windows.

- **The image library no longer treats a command that never started as a success.** A missing
  `ssh` used to read as success, and on the GUI thread it hung for the whole timeout first.

- **A push or fetch whose sending side fails is reported as failed.** Before, the result was taken
  from `docker load` alone.

- **An explicit VA-API render node works.** `--hwdec=/dev/dri/renderD128` looked for
  `/dev/dri/renderd128` instead and always fell back to software decode.

- **Remote deploys set up the container they deployed.** Several deploy steps ran `docker exec`
  on this machine instead of on the remote docker host: the boot-id ashmem link for Android 17
  WebViews, handing camera and USB audio nodes to their Android services, and the whole Play spoof
  stack. A remote container got none of them. A deploy with `play_spoof` on reported that the
  image was built without it, and a local container with the same name could be changed instead.

- **App windows check their own video path.** Sonar and other separate displays no longer wait
  for a packet from the main mirror's host encoder or report a false `serve unconfirmed` warning.
  An unrelated host-encoder failure also cannot reject the app window or restart Android during
  its launch.

- **Magisk startup builds the environment upstream expects.** BusyBox now has its applet
  directory, the daemon receives the certificate that identifies its official manager, and
  module mounting gets its scratch filesystem. This fixes boot errors and the official
  manager being rejected for a signature mismatch.

- **Rooted containers can install Magisk modules normally.** Startup now supplies the missing
  installer helpers in Magisk's data directory. Existing manager-installed helpers are preserved.

- **ARM downloads recover from an empty tablet-profile response.** When Play supplies no files for
  an automatically chosen density profile, the installer tries its ARM phone profile before
  changing the installed app. This fixes Sonar's empty download. Explicit profile choices are kept.

- **Sonar's ARM build opens from Remora's app launcher.** Its Flutter GPU renderer could crash or
  leave a black window on the host GPU. Remora restarts Sonar with its software-rendering launch flags;
  other apps keep their renderer.

- **App windows use a working encoder on NVIDIA.** A main mirror encoded on the host GPU could
  leave app windows trying the device's unusable HEVC encoder. Those windows now use software AVC
  when device VAAPI encoding is unavailable or a Venus profile uses host encoding, including
  hybrid Intel/NVIDIA systems. The main mirror keeps its host encoder.

- **CPU-rendered app surfaces display correctly with Venus.** CPU-write buffers now require
  linear memory, so a scanout preference cannot give a software renderer tiled memory and corrupt
  its pixels. GPU-only scanout buffers retain their preferred layout.

- **Denylisted apps lose access to Magisk's mounted files.** The container now uses the mount name
  ReZygisk's cleanup expects. The old generic mount name left Magisk and `su` visible in app
  namespaces. Shamiko's unsupported status and the failed basic-integrity verdict remain separate
  limitations.

- **The mirror stays up with the Play spoof stack on.** On a device's first boot with the stack,
  the mirror failed to connect with `DeadSystemException`: the framework restart that brings the
  stack up left the in-image agent talking to the old system server. The deploy now restarts the
  agent after it. Restarting it exposed a second fault: ReZygisk took the agent for a zygote,
  killed it four times, then stopped injecting for good, so a later framework restart came back
  without the stack. Remora's ReZygisk build now injects only processes started as a zygote.

- **The Magisk app survives the first boot with the Play spoof stack.** The same framework restart
  could catch Magisk installing its app at boot completion, and Android then deleted the
  half-installed package. Root kept working from a shell, but no app could ask for `su`. The deploy
  now puts the Magisk app back when it is missing after that restart.

- **LAN detection skips link-local addresses.** When the interface of the default route listed
  a link-local address (such as `169.254.x.x`) before its real one, Remora took the link-local
  address as the LAN, so the macvlan network handed to docker got the wrong subnet and host
  address. Only a global-scope address is used now, and an interface with no global address
  gives no LAN rather than a wrong one.

## [2026.11.3] - 2026-11-16

### Fixed

- **A fetched image is one row in the image library.** An official image showed up twice once
  it was fetched: as the local Docker image, and again as the source's listing marked
  `local ✓`. The Google Play layer over that image was a third row. The source is now named on
  the image's own row, and Fetch on that row still loads the source's current copy. The Play
  layer is collapsed under the image it was built over, and the Active image list no longer
  offers it, since the Google Play option is how a profile runs it. A tag that is offered but not
  yet fetched still gets its own `needs fetch ↓` row. A source that offers one of an image's
  other names now marks it `local ✓` too, where it used to say it needed a fetch.

- **Remora builds without Python again.** Since 2026.11.1 configuring the build required a
  Python 3 interpreter, although only the test suites run it, so a machine or a clean chroot
  without Python could not build Remora. CMake now looks for Python instead of requiring it.
  Without it, Remora still configures and builds: the three Python suites are left out and
  configure says so, and the prereqs suite skips its two image-helper cases. The `PKGBUILD` lists
  `python` and `openssl` in `checkdepends`, and the ebuild lists them as `USE=test` build
  dependencies through `python-any-r1`. Their test runs and CI's configure with
  `-DCMAKE_REQUIRE_FIND_PACKAGE_Python3=ON`, so a missing interpreter fails there instead of
  quietly dropping suites.
- **The packages say what Python is for.** The `PKGBUILD`'s optional `python`, the ebuild's
  optfeature and the Requirements page named only input sharing. Fetching official images,
  checking for their updates and adding Google Play run it too, on the machine that runs the
  containers, and the image fetch and update check also run `openssl`. The Requirements page no
  longer says that Remora ships no image.

## [2026.11.2] - 2026-11-16

### Added

- **New public releases reach the device through its own updater.** For a profile that deploys
  Remora's official image, `remora update-watch` checks the signed release catalog every six
  hours and shows a newer release in Android's *System updates*, with its size. *Download and
  apply* downloads and verifies it, keeps the previous image for rollback, builds the Google
  Play layer again when the profile has one, and restarts the device on it with its data kept. A
  failed download or restart is reported on that screen. `remora images check` asks the same
  question from a terminal.

- **The release fetch helper can report its progress.** `vendor/release/catalog.py fetch
  --progress` prints a `REMORA_FETCH_PROGRESS=` line as each part of the archive arrives
  (`download <done> <total>`, in bytes of the signed size), or `cached <total>` when a cached copy
  is reused, then `check` and `import` as those steps begin. Without the flag its output is
  unchanged, and nothing passes the flag yet: *System updates* still shows no download progress.

- **Google Play as a profile option.** The Image page's **Active image** card has an **Add
  Google Play services** toggle, saved in the profile as `google_play` and the accepted
  `play_terms` version. Turning it on asks for the provider's terms. Each connect then builds, or
  reuses, the private local Play overlay over whatever image the profile resolves to, on the
  profile's Docker host, and runs the device from it. An image update therefore brings Play
  along, which a profile pinned to an overlay never did. `plan` names the image the overlay goes
  on. A connect refuses when the accepted terms are missing or older than the installer's, and
  does nothing for an image that already includes Google apps.

- **Releases attach a Gentoo ebuild.** Each release now carries `remora-<version>.ebuild` beside
  the `PKGBUILD`, for a local overlay. The release workflow runs `tools/test-gentoo-ebuild.sh`
  on the template for that version before attaching it. The ebuild has not yet been built by
  Portage.

### Changed

- **The host frame encoder accepts only the encoders Remora uses.** `remora-frame-encoder
  --codec` takes `hevc`, `h265`, `h264` or `avc`, or names one backend: `hevc_vulkan`,
  `hevc_nvenc`, `h264_vulkan`, `h264_nvenc`, `av1_vulkan` or `av1_nvenc`. It used to hand any
  other name to FFmpeg and open whatever encoder that FFmpeg had. Now it refuses the name before
  it opens a GPU, `--bench` included. Remora's own deploys pass `hevc` or `h264`, so they are
  unaffected.

### Removed

- **The Image library's Install Google Play… and Remove Play overlay… buttons.** They made a
  Play image a profile had to be pinned to by hand, beside the profile option that does the whole
  job. The option's images appear in the list as a **Google Play layer**, which Delete removes.
  `remora play-install` still makes a standalone Play image from the command line.

### Fixed

- **`remora service <profile> --remove` cleans up after a deleted profile.** It used to refuse
  with "no such instance" once the profile was gone, leaving no command that removed its login
  unit and its two watchers. It now works from the unit names alone, and also deletes each unit's
  `.service.d` drop-in directory. It no longer reports success when a unit could not be stopped
  or disabled: that unit's files are kept, the reason is printed, and the command exits non-zero.
  A name whose units would include another existing profile's units is refused.
- **Deleting a profile in the workspace also removes its services.** Its login unit and its two
  watchers, with their `.service.d` drop-ins, used to stay behind, so every login started
  `remora up` for a profile that no longer existed. Delete now disables and removes them first,
  the same way `remora service <profile> --remove` does, and says so in its confirmation. If any
  of them cannot be removed, the profile is kept and the reason is shown, so the delete can be
  retried. Images, containers and device data are still untouched.

- **A release update no longer leaves its download behind.** Every fetch of an official image —
  `remora images fetch`, the workspace's Official downloads and Android's *Download and apply* —
  kept the downloaded archive in `~/.cache/remora/images/` for good, several hundred MB per
  release. The archive is now removed once its image has been verified, imported and promoted;
  an import that fails keeps it, so the retry does not download it again. Fetching a release that
  is already installed now downloads and verifies it again. Older images and rollback tags are
  still kept, as before.
- **The in-Android updater works again on bare and remote devices.** Its directory was mounted
  only by the retired `vm` backend, so the *System updates* screen could neither see an update
  nor ask for one. Each container now gets its own directory, mounted where the app looks, and a
  container created without it is recreated on the next connect. Profiles on one host no longer
  share one Apply signal, which could have updated the wrong device.
- **A redeploy that fails no longer leaves the device down.** When a connect had to replace the
  profile's own running container, it removed the container before any deploy step ran, so a
  failure in preflight, the image check or the host prerequisites left nothing running. The old
  container is now replaced only when the deploy reaches the step that creates the new one.
- **Apply in Android now redeploys with the host's GPU probed.** `remora update-watch` redeployed
  without the live GPU probe that `remora up` takes, so on an NVIDIA (Venus) host the update
  failed its host prerequisites every time.
- **The image library lists each image once.** An image with several names, such as a fetched
  release under its tag and its version name, was a row per name, each showing the full size.
  It is now one row, its other names in a tooltip. Delete removes all of them, and the Active
  image list still offers each name.
- **h265 works with the public image again in the workspace.** The Image page and Connect both
  decided whether an image ships the hardware HEVC encoder from `hwc2` in its tag, which the
  public image lacks. The Image page reset the codec to h264, and Connect stopped with "No h265
  encoder in this image". Both now ask the image registry, as the mirror does.
- **The in-Android updater follows profile changes.** `remora update-watch` read the profile once
  at start, so **Apply** in Android redeployed the settings it started with, undoing any change
  made in the workspace since. It now reads the profile on every check. With Google Play on, it
  compares the image the Play overlay was built on, rather than reporting an update forever.
- **`remora reset-data` also clears the profile's application menu.** The menu refresh keeps a
  folder whose device suddenly reports under half its apps, which protects it from a list read
  mid-boot. After a reset, that guard kept a launcher for every deleted app. The next connect now
  builds the folder again from the fresh device.
- **`remora images check` and `fetch` without `--tag` now say that the tag is missing.** They
  downloaded the catalog first and then reported "Requested tag is absent from the authenticated
  catalog", as though the catalog were at fault. They now stop before any download and name the
  flag, as `rollback` already did.

## [2026.11.1] - 2026-11-14

### Fixed

- **A source build no longer deadlocks on a tree that has never been built.** Before, with
  `mesa_source` enabled and no Mesa payload, staging refused, and `build-mesa.sh` needed a libdrm
  that only a build could make. Now `remora build --source` builds just libdrm, its backends and
  the libva headers that script reads. It reuses them when they are already built. It then stops
  with a nonzero status and prints the `build-mesa.sh` command to run before building again. It
  does not run that script, build the image or record the build as done. A failure during this
  preparation stops everything after it. A `public_release` profile refuses this preparation
  unless those libraries are already built. With the payload present, the build runs as before.
  This route is tested offline with fake commands only. It has not yet been run on a fresh tree.

## [2026.11.0] - 2026-11-13

### Added

- **Optional Google Play, installed locally.** From the Image library or `remora play-install`:
  downloads a pinned LiteGapps Android 17 x86_64 package directly on the Docker host after
  explicit terms acceptance, verifies archive/APK hashes against the signature audit, and creates
  a separate COPY-only `remora-local:` image. Rejects incompatible or Google/microG-containing
  bases, retains receipts and the original image/data, and can remove unused overlays. Public
  base-image redistribution remains subject to the separate image audit.
- **A redistributable Android 17 image.** The `public_release` build profile produces
  `remora24:x86_64-public`: x86_64 only, with no Google apps, ARM translation, Widevine, root or
  Play spoofing. The profile refuses those features. The build clears the previous build's installed
  partitions and generates an SBOM, and assembly ends with a release audit
  (`vendor/source-build/public-audit.py`). The audit walks the built image's files, ELF
  architectures, APK packages, ABI properties and licences, and fails the build on any excluded
  payload.
- **Official prebuilt images.** `remora images list|fetch|rollback` and the Image library's
  **Official downloads** source fetch Remora's audited image from the project's GitHub release.
  Official images come from a signed catalog: the signature, validity window, archive SHA-256,
  Docker identity and tags are all checked before `docker load`, and the previously active image
  is kept for rollback. Both Docker image stores are supported, classic and containerd.
  `vendor/release/package-release.py` packages an audited image with its SBOM, notices, audit,
  provenance and corresponding source, and signs the catalog.
- **A Gentoo ebuild template.** `packaging/remora.ebuild.in` is an EAPI 8 ebuild (`~amd64`) that
  builds Remora from a release's source tarball with the Gentoo equivalents of the Arch package's
  dependencies, for use as `remora-<version>.ebuild` in a local overlay.
  `tools/test-gentoo-ebuild.sh [<version>]` checks it offline. Releases do not attach the ebuild
  yet, and it has not yet been built by Portage.

### Changed

- **The source build container now runs in `containers-remorabuild.slice`, and gets 4 GiB of
  swap instead of as much swap as its memory cap.** The slice name nests the build under
  `containers.slice`, so a host that limits memory for all its containers counts the build in
  the same budget. With a memory cap set in the Source build card, `--memory-swap` is now the cap
  plus 4 GiB, not twice the cap: a build that spilled far into swap could make the whole host
  unresponsive instead of failing. A build that needs more memory needs a higher cap, not more
  swap. Neither slice needs to exist beforehand; systemd creates it, with no limits, if the host
  does not define one.

### Fixed

- The host frame encoder now runs on the GPU that rendered the frames. It used to open the first
  render node, so on a boot that enumerated the Intel GPU before the NVIDIA one, NVENC failed with
  "opening the encoder: Bad address" and the mirror reported "exited immediately after 5 attempts".
  A mirror or encoder that dies is now reported with its own last log line, not another process's.
- Removed the incorrect mandatory ARM-translation dependency from `gapps`, after verifying the
  x86_64 APKs and a fresh bridge-free Android 17 boot with the Play Store's unauthenticated screen.
- Images built without `arm_translate` no longer carry the ARM bridge, and no longer advertise
  `arm64-v8a`. Assembly used to overlay the bridge whenever its payload was present, and the device
  config advertised the ABI regardless, so ARM-only apps installed and then crashed.
- Re-staging `device/remora` over a copy it could not fully remove (for example, root-owned files
  left by a staging run inside the builder) now refuses and names the fix. Previously it nested the
  new copy inside the old one and marked the broken result as current.
- The source-built Mesa now carries licence metadata, so the image's NOTICE and SBOM include Mesa,
  LLVM, expat and the Rust runtime that are linked into it.
- The mirror on a Google Play overlay (or any image Remora does not have registered) no longer
  dies on the VAAPI H.264 encoder where none can run, in guest rendering or on a GPU without VA-API
  encode: it now uses the software encoder there, as the registered `-hwc2` images already did.

## [2026.10.0] - 2026-10-02

### Added

- **Release packages.** Each release now publishes a source tarball, a `.deb` for Ubuntu 24.04
  (amd64) and an Arch Linux `PKGBUILD`, with SHA-256 checksums, a CycloneDX SBOM and a
  build-provenance attestation you can check with
  `gh attestation verify <file> --repo EtherAura/Remora`. The `.deb` carries no host frame
  encoder: Ubuntu 24.04's FFmpeg is too old to build it.
- **The native helpers are built with Remora.** `cmake --build` now also compiles `fwd` and
  `uinput-kbd`, which every container needs, and — when their libraries are installed — the host
  frame encoder (`host_encode`, FFmpeg 7 or newer) and decoder (`host_decode`). Before, only a
  separate `make -C vendor/native` built them, so a fresh build and install could be missing
  `fwd`. Configure reports which optional helpers it builds, and why it skipped any.
- `remora --version`.
- `adb_bind=` — the address a bridge-mode instance's adb port is published on (see Security).
- `remora reddit-login --cookie -` reads the session cookie from stdin.

### Changed

- **Mirror protocol v3, Remora's own wire format.** Every connection carries size-prefixed,
  typed records, so either side skips a message it does not know instead of dropping the
  connection, and when a video stream cannot start or fails, the agent says why. Pointer
  positions travel as fractions of the frame, so neither side needs the other's resolution. A
  client and an agent that speak different protocol versions refuse each other with a message
  naming what to update. **Images built before this release need a rebuild** for the new agent.
- **Android 17 no longer needs the host ashmem module.** Android 17 runs on memfd: it boots,
  renders WebView, decodes video in hardware and mirrors with no `/dev/ashmem` device at all, on
  guest, Intel and NVIDIA rendering alike. `remora check`, the workspace and the deploy preflight
  now ask for the module only for Android 16 images.
- **Guest-rendered profiles stream H.264.** Guest GPU mode has no hardware HEVC encoder, so a
  `gpu_mode=guest` profile now resolves to H.264 rather than asking for a codec that is not there.

### Fixed

- Stopping a mirror session in the middle of a frame no longer takes the device agent down with
  it.
- A video encoder that accepts frames but never produces output now gets one fallback to the
  default encoder, and then a stated error, instead of leaving the mirror waiting.
- `--help` or `-h` after any command prints the usage. Commands used to ignore it and run, so
  `remora up --help` deployed the active profile, and `remora gui --help` opened the workspace.
- Android 17 source builds failed at `repo sync`: four projects were pinned to commits that were
  never published upstream. They are pinned to their upstream parents now, and the one change
  those pins carried is applied as a patch instead.

### Security

- **adb is published on loopback for `bare` instances.** adb is a root shell into the device, and
  a bridge-mode instance used to publish it on every interface of the host, reachable from the
  local network. A `bare` instance now publishes it on `127.0.0.1` only; `remote` instances keep
  every interface, because the client connects from another machine, and `adb_bind=` narrows or
  widens either. Existing containers change when they are next recreated.
- **The Google checkin identity Remora keeps per instance is owner-only from the moment it is
  written**, and so is its directory. It used to be created with the default mode and tightened
  only afterwards, in a directory other users could list.
- **The Reddit session cookie never appears on a command line.** Logging the Reddit app in used to
  pass the cookie to `docker exec` (base64-encoded) and to `sqlite3`, where any user on the host
  could read it through `ps` while the login ran, and on a remote target it was staged in the
  docker host's `/tmp` under a predictable name with the default mode. It now travels through
  private files and stdin only, remote staging uses a private temporary file that is removed on
  every path, and the CLI takes the cookie on stdin (`--cookie -`).

## [2026.09] - 2026-09-28

First public release.

- **Compose the image**: pick Android 16 or 17 (LineageOS 23 / 24) and toggle each build feature,
  each shown at its honest status; Remora builds the image from source when you don't have it.
- **Deploy it where you want**: `bare` (docker on this machine) or `remote` (any docker host over
  ssh). Both reach a real GPU — the host's render node directly, or NVIDIA through a Venus render
  server.
- **Check readiness first**: a read-only probe of the target that names what is missing and how
  to fix it.
- **Deploy and connect** through a staged bring-up with per-step progress and captured errors,
  then mirror with Remora's own Qt/FFmpeg client and an agent baked into the image — video, audio,
  input, clipboard, desktop-mode displays and app listing.

[Unreleased]: https://github.com/EtherAura/Remora/compare/v2026.12.9...HEAD
[2026.12.9]: https://github.com/EtherAura/Remora/compare/v2026.12.8...v2026.12.9
[2026.12.8]: https://github.com/EtherAura/Remora/compare/v2026.12.7...v2026.12.8
[2026.12.7]: https://github.com/EtherAura/Remora/compare/v2026.12.6...v2026.12.7
[2026.12.6]: https://github.com/EtherAura/Remora/compare/v2026.12.5...v2026.12.6
[2026.12.5]: https://github.com/EtherAura/Remora/compare/v2026.12.4...v2026.12.5
[2026.12.4]: https://github.com/EtherAura/Remora/compare/v2026.12.3...v2026.12.4
[2026.12.3]: https://github.com/EtherAura/Remora/compare/v2026.12.2...v2026.12.3
[2026.12.2]: https://github.com/EtherAura/Remora/compare/v2026.12.1...v2026.12.2
[2026.12.1]: https://github.com/EtherAura/Remora/compare/v2026.12.0...v2026.12.1
[2026.12.0]: https://github.com/EtherAura/Remora/compare/v2026.11.11...v2026.12.0
[2026.11.11]: https://github.com/EtherAura/Remora/compare/v2026.11.10...v2026.11.11
[2026.11.10]: https://github.com/EtherAura/Remora/compare/v2026.11.9...v2026.11.10
[2026.11.9]: https://github.com/EtherAura/Remora/compare/v2026.11.8...v2026.11.9
[2026.11.8]: https://github.com/EtherAura/Remora/compare/v2026.11.6...v2026.11.8
[2026.11.6]: https://github.com/EtherAura/Remora/compare/v2026.11.5...v2026.11.6
[2026.11.5]: https://github.com/EtherAura/Remora/compare/v2026.11.4...v2026.11.5
[2026.11.4]: https://github.com/EtherAura/Remora/compare/v2026.11.3...v2026.11.4
[2026.11.3]: https://github.com/EtherAura/Remora/compare/v2026.11.2...v2026.11.3
[2026.11.2]: https://github.com/EtherAura/Remora/compare/v2026.11.1...v2026.11.2
[2026.11.1]: https://github.com/EtherAura/Remora/compare/v2026.11.0...v2026.11.1
[2026.11.0]: https://github.com/EtherAura/Remora/compare/v2026.10.0...v2026.11.0
[2026.10.0]: https://github.com/EtherAura/Remora/compare/edf8471e0a38447667502e70c19115ee6c014083...v2026.10.0
[2026.09]: https://github.com/EtherAura/Remora/commit/edf8471e0a38447667502e70c19115ee6c014083
