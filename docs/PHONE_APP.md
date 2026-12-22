# The phone app

From an Android phone, wherever it is, open any app on the computer: the computer's own Linux
apps, and the Android apps of a running Remora instance, each on a screen of its own sized to the
phone. This page is the design. What exists is a preview: the phone app in `phone/` (built as
[phone/README.md](../phone/README.md) says), `remora link`, which lets a paired phone in, and
`remora-host-agent`, which serves the computer's own apps. The reverse direction, phone apps on
the computer, comes later (§5).

Naming: "companion apps" already means the system apps bind-mounted into a container, so the new
thing is **the phone app**.

## 1. One protocol for every source

The phone app speaks protocol v3 ([MIRROR_AGENT.md](MIRROR_AGENT.md),
[MIRROR_PROTOCOL.md](MIRROR_PROTOCOL.md)) to everything it shows. A Remora instance is served by
the agent it already has. The computer's Linux apps are served by the **host agent**, which
implements the same session kinds: `list-apps` from the desktop entries, `new-display` with
`start_app`, a video and an audio connection, and the same control messages. So the phone has one
decoder, one input mapper and one launcher with a section per source.

The phone reads video packets and displays decoded frames on separate threads. A tap may
produce just one frame. The decoder can finish that frame while the reader waits for more
data. After a stall, the output thread checks for up to four newer decoded pictures
without waiting. It releases an older picture without displaying it only after receiving a
newer one. The limit keeps the screen updating even during a continuous burst. On a resize
the phone stops the old output thread before releasing its decoder.

For touch input the view requests unbuffered dispatch. Each move carries all current fingers
in one write. If the socket is busy, a newer move can replace the last unsent move. A press,
release, cancellation, key or other control message always keeps its place in the sequence.
Each finger sends its own down and up with a stable contact ID. The agent assigns the Android
pointer index, which can change while that finger is still down. Cancel ends the whole gesture.

Android app sessions request `low_latency=true`. On software-rendered guests that advertise
the native AVC encoder, the phone selects it explicitly so *Full* can keep the phone's pixel
dimensions and density through rotation. This requires both the updated phone app and the
image with the native library. Other guests keep the link's codec selection, including
hardware encoding where available. Both software paths can skip obsolete input frames
under load. The phone still decodes every compressed frame in order.

While a session is in the foreground, the app requests Android's low-latency Wi-Fi mode
to reduce delays from radio power saving. The `WAKE_LOCK` permission is for this Wi-Fi
lock. The app releases it on pause, even if audio continues. Android can ignore the
request, and using it may increase battery use during play.

Two additions to the protocol: `app-icon`, the app's launcher icon as a PNG (on the computer, from
the desktop's icon theme; on a profile's Android, from its package manager), because a phone has
no shell on the device to ask; and a source description in the listing, so the phone can default
to a pointer mode for desktop apps. For a Linux app, the package field of `list-apps` carries the
desktop-file id.

Positional input is a fraction of the frame, so the two ends never need the same screen size.

## 2. The phone always dials the computer

A phone roams across networks and sits behind NAT, so the computer runs a small **link service**
(`remora link serve`). Pairing is by a QR code that `remora link pair` or the workspace's Phone
page shows: the computer's address, its certificate fingerprint and a one-time token. The phone
app scans it with its own camera and decoder, and the code is also a link the app opens, so the
phone's camera app or a pasted link pair it as well. After that,
every connection is TLS with both certificates pinned, carrying protocol v3 unchanged. The link
bridges a phone to each running instance's agent over the forward that exists already, and to the
host agent locally. The wire format is [LINK_PROTOCOL.md](LINK_PROTOCOL.md). Away from home, the
phone reaches the computer through the user's own VPN; Remora runs no relay.

On Android 17 and later, Remora checks `ACCESS_LOCAL_NETWORK` before pairing, refreshing
saved computers or restoring a session. The empty computer list and the scanner can open
without the permission. When access is denied, Remora explains how to grant *Nearby devices*
and keeps the pairing link available for a retry. The socket check also covers background
connections if access changes while the app is running.

## 3. Linux apps: a virtual screen in the live Plasma session

A Linux app needs a screen of the phone's size that it can be shown on, captured from and driven
through. Two ways were weighed:

| | A — a virtual output in the live session | B — a nested headless compositor per app |
|---|---|---|
| Single-instance apps (browsers, file managers, most KDE apps) | **Work** — a new window of the running instance is placed on the phone's output | **Fail** — the request goes to the running instance and the window opens on the desk; browsers refuse a second process on one profile |
| Desk locked | The lock screen covers the virtual output too; unlocking from the phone unlocks the session | Unaffected |
| Desk in use at the same time | One seat: keyboard focus is shared | Independent |
| Needs | A logged-in Plasma session | Nothing — works on a host with no desktop |

**A is the first version**, because the apps people want on a phone are overwhelmingly the
single-instance ones, and B cannot show them. It needs KDE Plasma 6. The interfaces it uses,
`zkde_screencast_unstable_v1` (`stream_virtual_output`) and fake input, come with no consent
dialog, which matters because nobody is at the desk to answer one. KWin restricts them to programs
whose desktop entry lists them in `X-KDE-Wayland-Interfaces`, and the agent ships that entry.

B remains the answer for hosts with no desktop session (a `remote` docker host) and comes later,
behind the same internal interface: *a screen of this size, this app on it, its frames, this
input*. Another desktop would go through the xdg-desktop-portal ScreenCast/RemoteDesktop pair, with
a restore token granted once at the desk.

### The virtual output and the desk

- **Size in pixels, scale from the layout.** KWin makes the width and height it is sent the
  output's mode in pixels, although the protocol calls them logical, and ignores the scale. The
  agent asks for the phone's pixels and sets the scale with the layout below, in KWin's own steps
  of 1/120. A change of scale alone (the phone app's *Scale*) is that layout applied again: the
  output, its capture and the encoder stay as they are.
- **The app must fit.** KWin keeps a window that cannot be as small as an output off it, so Elisa,
  at least 612x459, opened on the desk from a phone whose screen is 997x448 at its own scale 3.
  The session's script reports each window's minimum size, and the agent lowers the output's scale
  to the largest that holds it (in KWin's steps, never below 0.5) and places the window again.
- **The physical monitors stay where they are.** KWin lays out a set of outputs it has never seen
  from scratch, which moves the physical ones. The agent records their positions and priorities
  first, puts them back, and parks the virtual output outside their bounding box with the lowest
  priority, so no desk panel moves onto the phone's screen. By default it touches their right
  edge, so the phone's screen extends the desk: the desk's pointer and windows can cross onto it.
  A session can ask for it to stand apart instead (the phone app's *Desk: Separate*, the
  `extend_desk=false` option or a DESK message): it is then placed 2000 logical pixels beyond the
  rest. KWin moves the pointer to whichever output is nearest where a motion would take it, so a
  gap holds only if no motion can land nearer its far side; a pixel's gap would not. The phone's
  pointer mode still takes the desk's one pointer there, and nothing at the desk can bring it back
  across the gap, so the session's script reports where the pointer was when it came onto the
  phone's screen, and the agent puts it back there once the phone's pointer has rested for 1.5 s
  with no button held. A monitor that mirrors another is never
  named in that repair: it is shown at its source's geometry, and setting its own position would
  stop the mirroring.
- **Each session has its own stream.** A second consumer on an existing stream receives no
  frames, so the agent requests a stream per session and is its only consumer.
- **The lock.** The lock screen covers a virtual output like any other, so using an app from a
  locked desk means unlocking it from the phone. The agent locks the desk again when the last
  phone session ends, if it was locked when the first began. Switching the desk's monitors off
  meanwhile was tried and dropped: KWin turns a blanked monitor back on at the phone's next input,
  and a mirrored monitor cannot be switched off on its own.
- **GPU memory.** A session's frames live on the GPU that drives the desk, so a session that
  would leave that GPU too little memory for the desk is refused. A session is counted at what it
  was measured to take (the encoder about 190 MiB plus 57 a megapixel, KWin's buffers and the
  app's own), and it must leave 1.3 GiB free (`remora-host-agent serve --vram-reserve`): on an
  8 GB card a monitor's mode set failed with about that much free, and the monitor stayed dark
  until memory was freed. `--vram-reserve auto` keeps twice the lit monitors' screen buffers free
  instead, which is less and closer to that edge. The phone app's *Session size* setting asks for
  a smaller screen than the phone's, which the phone scales up, to spare the GPU and the network.

### The app on it

The agent launches the app the way the desktop launches it and places its window with a KWin script
per session, the one place that can move a window onto an output. Which window is the app's is
decided by desktop-file id, never by process id: a single-instance app answers a launch with a new
window of the process already running, and an app that was already open only asks for its existing
window to be activated, which KWin's focus-stealing prevention usually turns into a request for
attention. The script watches for both. A new window that names another desktop file, or none (an
X11 program whose class matches no desktop file, such as one Wine runs), is still the app's when
its process runs in the systemd unit KIO started the app in, `app-<desktop-file id>@….service`: the
script asks the agent, which reads the process's cgroup (`core/LaunchUnit`). Such a window used to
open on the desk and stay there. The phone's windows are borderless, maximized and on every virtual
desktop and every activity, because both are global across outputs and switching either at the desk
must not take the app off the phone. Maximized is also what keeps a tiling script off it:
Krohnkite, like the others, leaves a maximized or full-screen window where it is and arranges every
other one. The window is sent to the output through KWin before it is maximized: a geometry set
from a script takes effect only once the app answers it, so a maximize asked for meanwhile was done
on the output the window opened on, where Krohnkite then sized it as a tile. A new window is placed
once KWin has announced it, never when it is first activated: KWin activates it a moment before,
and a move made then did not take. KWin announces a window to a plain script such as the session's
before a declarative one such as Krohnkite, which then finds the window unmaximized (KWin reports a
maximize once the app has answered it), tiles it and holds it to the tile. So a placed window found
off the phone's output, or there but not filling it once its maximize has landed, is placed again,
three times at most; a window already maximized is maximized again by way of maximized vertically,
which every script listening by then hears of.

The phone's *Window* setting makes the app smaller than the phone's screen, and *Fit* says which
sides: *Stretch* both, *Width* only the height (the app keeps the screen's full width), *Height*
only the width. It does so in one of two ways. With *Bypass desktop* on, the default, the phone's
view of the session shrinks to that share of the screen, centred on black; the session's screen
follows the view's size, as it follows a rotation, so the app's window, still maximized, fills a
smaller screen at the same density. No desktop shows and no tiling script touches it. With it off,
the session's screen stays the phone's size and the window is a desk window like any other at that
share of it (`window=<width>x<height>` and `desktop=true` when the session opens, or a WINDOW
message): centred, never below its minimum size, with its title bar, so the phone's pointer can
move it and resize it from an edge, the desktop behind it, and the desk's tiling scripts arranging
it as they would any window. When the session ends, a window that was already on the desk goes back
exactly as it was — where it was, and maximized or minimized again if it had been, as recorded
before the launch, since a launch that activates a window unminimizes it — and one opened for the
phone is minimized, not closed.

The phone's *Taskbar* setting, per source and off by default, puts the system's taskbar on the
session's screen (`taskbar=true` when the session opens, or a TASKBAR message). Off, the phone
shows the app and nothing else, and has its own ways home and back. On, here, the agent makes a
Plasma panel on the output through plasmashell's scripting interface, with the default panel's
widgets (`PlasmaPanel`), moves it to the new output after a reflow, and removes it when the setting
goes off or the session ends; KWin keeps the maximized window above it. Plasma numbers screens by
its own rounding of a fractionally scaled output's size, a pixel under KWin's, so the agent finds
the panel's screen by position. Each panel it makes is marked in its configuration, and the agent
removes marked panels when it starts, so a panel left by an agent that crashed does not appear on
the next output to take that screen. On Windows the taskbar on the session's monitor is hidden
(§3b). On Android it is the status and navigation bars, which a display has or lacks from when it
is made, so there a change waits for the app to open again.

### Frames

Frames arrive from PipeWire as DMA-BUFs and feed the encoder `remora-frame-encoder` (DMA-BUF →
Vulkan → hardware encoder → protocol v3 video records) on the GPU that rendered them, so they
never leave it. The agent accepts every layout KWin offers except the two no importer can take:
the compressed layouts NVIDIA's Vulkan refuses, and the implicit modifier. It holds the newest
frame rather than handing it straight back, so KWin cannot draw into a buffer the encoder may
still be reading, and so the encoder can be served that frame again at once if it asks.

One exception: an output smaller than 1600 pixels on its long side, drawn by NVIDIA, takes its
frames through shared memory, which KWin reads back and the encoder copies (`core/CapturePath`).
Through DMA-BUF such an output came with one of KWin's three buffers solid black every time it came
round, a black frame in every three: the phone app's *Light* size (1280 pixels) flickered.
Measured on KWin 6.8.3 and NVIDIA 620.73, black at 574x1280 and 576x1280 at every density tried,
clean from 720x1600 up; nothing KWin drew reached that buffer. The copy costs little at that size.

A session's video connection may go and come back. The phone lets its picture go while it is
away, with the screen off or another app in front, keeps the session and its sound, and attaches
a new video connection on its return; the encoder opens every new one with a keyframe. The phone
ends a session after five minutes away, and the agent's encoder gives up a little later on its
own. A client that never attaches its video is ended after 30 seconds.

### Reflow

A rotated phone, a resized window or the phone's on-screen keyboard reflows the app to the new
shape rather than stretching it. KWin cannot resize a virtual output, so a new one comes up beside
the old, the app moves over, a capture of the new one replaces the old capture on the same
encoder, and only then does the old output go. Density follows the long side, as the in-image
agent's reflow does, unless the RESIZE names one: the phone app always does, since its scale is
the client's to set, and the named density is the anchor for later ones.

### Input

Fake input drives pointer, touch, keys and keysyms. A pointer or a touch lands on the virtual
output by position, and it moves the desk's one real pointer there: the shared seat, in practice.
Keys go to whichever window has keyboard focus, so the agent tracks it: the session's KWin script
reports whether focus is on a window on the phone's screen (one it placed, or a dialog over it; not
the desktop there, where typing starts a search on the desk). Pointer and touch events pass
immediately, and a touch can focus the app by itself. When KWin reports that the session's
window gained focus, the agent gives it 100 ms to settle. Keys are queued during that wait
and replayed in the order the phone sent them once focus settles. If focus goes elsewhere
before then, the queue expires immediately. If the session's window lacks focus and no
settling timer is running, keys that would have to wait expire immediately too. Expired
keystrokes are never typed later.

A key already pressed into the session's window still gets its release wherever focus went,
so it cannot stay down on the shared seat. The release goes through immediately unless a
key is already waiting. In that case the release queues behind it so a modifier's release
cannot overtake the key it modifies. On expiry, only releases for keys already pressed into
the session's window are sent. When the queue expires,
the agent can send the phone a NOTICE advising you to tap the app, then type. The agent used
to take focus back to type the phone's keys, which interrupted whoever was working at the
desk and could send the keys into their windows.

The desk and the phone share one seat — one keyboard focus, one pointer — so using both at
once takes turns. Desktop apps are pointer-first, so the phone has a pointer mode, on for
this computer's apps (the source's `kind` is `computer`) and off for Android's, and switched
per source in the session's controls: the
pointer goes where the finger is, a tap clicks there, a long press clicks the secondary button, one
finger dragged holds the primary button, and two fingers scroll, the content following them.

Typed text has no simple path on Wayland: it goes as keysyms, and a paste goes through the
clipboard (the agent sets the desk's clipboard and presses Ctrl+V in the app). KWin types a keysym
by setting the modifier state around it, but an input method holding the keyboard (Plasma's own)
learns that state only from real keys, after the fact, so the agent reads the desk's keymap and
holds the real Shift or AltGr key around any character that needs it. The clipboard
follows in both directions through Klipper, the session's own clipboard reader and writer, over
D-Bus.

### Sound

The sound is that app's own. It goes to a sink of the session's own, whose monitor is encoded as
Opus, so it plays on the phone instead of the desk, and nothing else the desk plays goes with it.
The sink exists before the app is launched, and the app is launched pointed at it (`PULSE_SINK`),
so its sound and its children's starts on the phone. An app that was already running (a
single-instance app's process) or that is started by D-Bus activation did not get that
environment, and an app that talks to PipeWire itself (VLC 4) reads no `PULSE_SINK`: their
playback streams, matched by the processes behind the session's windows and their children, are
moved to the sink as they appear, so the first moment of each can still play on the desk. A
native PipeWire stream names no process of its own; it is matched through its client's
(`pipewire.sec.pid`, which the server sets). `PIPEWIRE_NODE` would start such an app on the sink,
but libpipewire takes it as the target of every stream the app opens, recording ones too, so the
app would record the sink instead of the desk's microphone. When the session ends the sink goes,
and an app still pointed at it falls back to the desk's own output.

## 3b. Windows apps: a monitor of the Virtual Display Driver

On Windows the host agent is `remora-host-agent.exe` (`src/hostagent/win/`), and the same design
holds with Windows' parts: the app's window on a monitor beside the desk, the session's frames
captured from it, its input injected into it, its sound from its own process.

- **The screen** is one of the Virtual Display Driver's monitors (VirtualDrivers, MIT, IddCx; the
  installer adds it). Windows keeps a driver's monitors in the desk like any other, so the agent
  keeps them detached while no phone uses one, and a session attaches one right of the desk. The
  driver cannot make a monitor of a new size at runtime, only switch among the modes its settings
  list, and it presents no monitor at all with 56 modes or more (48 work): the installer writes 48
  phone and tablet shapes, and a session takes the one closest to the phone's (`Modes.h`). The
  scale is Windows' step nearest the phone's density, which Windows caps by the monitor's size.
- **The app** starts from the shell's Apps folder (a Store app by its application user model id,
  which names its process), and its new windows move onto the monitor, maximized. Later windows
  follow when their process is one already placed, so a window opened at the desk stays there. A
  Store app's frame window belongs to ApplicationFrameHost, which draws every Store app's frame, so
  a window's process is that of the app inside it: by the frame's own, any Store app opened at the
  desk would follow onto the phone. When the session ends its windows are minimized onto the
  desk's main monitor (left on the monitor, Windows would move them back onto the phone's screen
  whenever a monitor came there again), and the next session of the same app takes back one still
  minimized rather than starting another: Calculator, for one, opens a window and a process for
  every start.
- **The taskbar.** Explorer puts a taskbar on every monitor. With the phone's *Taskbar* off, the
  default, the agent hides that monitor's taskbar window and sizes the app's window over the whole
  monitor, restored, its invisible resize borders outside: a maximized window stops at the work
  area, and Explorer keeps the hidden taskbar's room out of it, setting it back at once if anything
  else changes it. Explorer shows the taskbar again when the desk changes, and an app the phone
  maximizes shrinks to the work area, so the agent checks both every 0.4 s. Nothing lasting is
  changed: the taskbar goes with the monitor.
- **Frames** come from DXGI desktop duplication of that monitor, and FFmpeg encodes them with the
  first encoder that takes a frame: NVENC, Quick Sync or AMF when the GPU has one, else Media
  Foundation, which every Windows has. One that opens and then refuses frames, as Media
  Foundation's H.265 does in a virtual machine, is passed over, and an H.265 session goes on to
  H.264, which every client decodes; START waits for that encoder, since it names the codec. Media
  Foundation's software H.264 keeps eight frames in flight whatever its low-latency setting (FFmpeg
  sets it as a VT_UI4, Windows documents a VT_BOOL), so on a still screen the agent feeds it the last
  frame again at once until a frame after the last change is out. This also lets older versions
  of the phone app display the change when they check for output on the next packet.
- **Input** goes through the same translator (`core/HostInput`) into touch injection, SendInput for
  the pointer and wheel, scancodes for keys and Unicode for text. One desk, as on Linux.
- **Sound** is WASAPI process loopback of the app's process tree, encoded as Opus. It cannot be
  taken off the desk's speakers: Windows has no per-app route that is not the app's volume.

`remora link serve` starts the agent beside itself, in the desktop session where the apps run.

## 4. A phone is a linked device, not a backend

A phone has no image, no container and no deployment. It is something the mirror attaches to and
the link service knows about, and the backend policy (local or remote, nothing else) is
untouched.

## 5. Phone apps on the computer: later, and only with the shell uid

Launching another app's activity onto a virtual display an app created needs a *trusted* display,
and `ADD_TRUSTED_DISPLAY` is `signature|role`. Every role that grants it (app streaming,
nearby-device streaming, virtual device, system shell) is `systemOnly`, and `INJECT_EVENTS` is
signature-only. The shell package holds all of them. So an ordinary app on a stock phone cannot do
what the agent does; screen capture plus an accessibility service can only mirror the phone's own
screen, behind a consent prompt each session.

The phone side of this direction is therefore the agent itself, run as uid 2000: started from the
computer over adb (USB or wireless debugging), by the phone app through the phone's own wireless
debugging connection, or as root. Unlike the image's agent it has to run on frameworks Remora did
not build, so it carries a compatibility layer and a separate build; the image's agent stays
reflection-free. Google has been reported to be weighing restrictions on a phone's adb connection
to itself; if that lands, only the computer-started and root routes remain.

## Distribution

Android developer verification is enforced in Brazil, Indonesia, Singapore and Thailand since
September 2026 and worldwide from 2027. An APK from an unregistered developer needs the "advanced
flow" (developer options and a 24-hour wait), except when it is installed over adb, which skips
it, as it does for updates. Registering as a developer is the route for a phone app people install
themselves.
