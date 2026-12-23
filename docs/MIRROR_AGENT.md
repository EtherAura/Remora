# The Remora agent (protocol v3)

The device-side half of the mirror. It is a **persistent agent living in the image**: started by
Android init at boot, supervised by init, and speaking a versioned protocol to the desktop client,
`remora mirror` (`src/mirror/`). Its sources are in `agent/`; the `mirror_agent` build feature bakes
it into the image. It replaced a server jar that was pushed over adb and bootstrapped through
`app_process` for every session.

## Why owning the image changes the design

A mirror server built to run on *someone else's* Android has to use reflection over hidden APIs
that shift per release, gate on an exact client/server version because both ship as one artifact,
push and spawn itself per session because nothing persists, and live with shell-uid capabilities
because adbd is the only way in. None of that applies to an image Remora builds:

- **No reflection.** The agent compiles in-tree against the platform `framework.jar` (the full jar,
  hidden APIs included). Internal API drift becomes a compile error at image-build time, not a
  runtime crash.
- **No sepolicy work.** The image runs with SELinux stubbed (the `container_compat_patches`
  feature), so an init service declaration suffices.
- **No push, no per-session bootstrap.** Init starts the agent at every boot — including container
  restarts Remora never sees — and restarts it if it crashes, with no host-side babysitting.
- **No exact-match version gate.** A versioned hello with capability flags replaces it; client and
  agent evolve independently.

## Lifecycle

The agent is an init service:

```
service remora_agent /system/bin/app_process -Djava.class.path=<agent jar or dex> /system/bin com.remora.agent.Main
    class late_start
    user shell
    group shell log
    disabled            # started by the sys.boot_completed trigger

on property:sys.boot_completed=1
    start remora_agent
```

`user shell` gives it the capability set a mirror needs (input injection, SurfaceControl,
MediaCodec) and, because uid 2000 owns `com.android.shell`, which holds
`READ_CLIPBOARD_IN_BACKGROUND`, the clipboard from the background too. It starts at
`sys.boot_completed` rather than with its class because it binds system services that do not exist
in early boot.

There are two ways it gets into a container, and the resolver picks exactly one:

- **Baked** (how images ship). The `mirror_agent` build feature adds the soong module and its rc
  (`vendor/source-build/features/remora_agent/`), installing the agent as
  `/system_ext/framework/remora-agent.jar`. A profile whose image bakes the agent — `mirror_agent`
  in its features, or an image tag registered as providing it — gets **no** agent mounts, because a
  second definition of `service remora_agent` is a duplicate init discards, and which of the two it
  read first would be a parse-order accident.
- **Mounted** (the development loop). `agent/build.sh <tree>` compiles the dex against a built
  source tree and writes `vendor/agent/agent.dex`. For an image that does not bake the agent, a
  deploy bind-mounts that dex at `/remora/agent.dex` and `vendor/container-scripts/remora-agent.rc`
  at `/vendor/etc/init/remora-agent.rc`. Iterate by rebuilding the dex and running
  `setprop ctl.restart remora_agent` — no image rebuild. Both mounts are skipped when the dex has
  not been built, since an rc whose class path is missing is a service init retries forever.

An image with neither has no agent, and the mirror **refuses** to start with a message naming the
fix: `no in-image agent (…) — rebuild the image with the mirror_agent feature`. There is no
fallback to another device-side path.

### The framework, without reflection

The agent bootstraps like a system service, not like an app: `Looper.prepareMainLooper()`, then
`ActivityThread.systemMain()` for the system context, and `main()` parks in `Looper.loop()` because
clipboard change callbacks dispatch through a `Handler` on that looper — the accept loop gets its
own thread. Hidden APIs are plain calls: `InputManagerGlobal.injectInputEvent`,
`InputEvent.setDisplayId`, `MotionEvent.setActionButton`, `IStatusBarService`,
`DisplayManagerGlobal.getDisplayInfo`. One identity fix-up remains: the system context's package is
`android`, which uid 2000 does not own, so `ShellContext` re-attributes it to `com.android.shell`
and managers that need that identity (the clipboard) are constructed directly against it.

## Transport

The agent listens on **`localabstract:remora_agent`** — a fixed name, because a persistent agent
needs no per-session id — and the client reaches it through an adb **forward** tunnel on a local
port in 27183–27199. adb's key-based auth stays the trust boundary, and it works identically for
`backend=remote` over ssh.

The agent answers only a peer running as root or shell, which adbd always is, and closes any other
connection unanswered (`Main.trustedPeer`). Nothing else fences the socket: an abstract name has no
file permissions, and SELinux is off in the container, so without the check any app could capture
the screen, inject input or attach to a session's video with the agent's shell identity.

Because the agent is always listening, the client always dials in, and the connect itself is the
probe: an image with no agent refuses the connection, and the hello reply proves what answered.
Running out of tunnel ports is reported as a host-side problem (`could not open an adb tunnel to the
device`), not as a missing agent.

## Session setup

Every connection opens with a hello, then a role byte saying what the connection is for, then the
session request (control) or the attach (video, audio). After that the connection carries the
records specified in [MIRROR_PROTOCOL.md](MIRROR_PROTOCOL.md) — stream records on video and audio,
control and device messages on control. All integers are big-endian.

### Connection hello (every connection)

```
client → agent:  "RMRA"  u16 protoVersion  u16 flags(reserved=0)
agent  → client: "RMRA"  u16 protoVersion  u16 capabilities
```

The current version is 3. Each side states its own version and there is no negotiating down: a
version is a record format, and a peer that speaks another one is refused. The agent drops a
client that does not state 3; the client refuses an agent that does not, naming the side to update
— an older agent means rebuilding the image, a newer one means updating Remora. Records skip
unknown types, so additions that fit the format need no new version. The agent sets bit 0
(`0x0001`) when a guest using software graphics has loaded the native `remora.x264` encoder.
Clients ignore unknown bits.

### Connection role

One socket name serves every kind of connection, so the byte right after the hello says which:

```
u8 role        0=control  1=video  2=audio
```

Without it, a control connection opening a mirror session (kind 1) and a video connection
attaching would both lead with `0x01`, and the agent could not tell them apart before reading
role-specific fields. Making audio a role rather than a positional third socket means a session
without video no longer renumbers everything after it.

### Control connection: session request

After the role byte, the client sends one session request:

```
u8  kind       1=mirror  2=compose  3=new-display  4=list-apps  5=app-icon
u16 optLen     then optLen bytes of UTF-8 "key=value\n" lines
```

The options the agent reads: `video_codec` (`h264`, `h265`, `av1`; default h264),
`video_encoder`, `video_bit_rate`, `max_size`, `max_fps`, `display_id`, `new_display`
(`WxH[/dpi]`, or empty to follow the main display), `start_app`, `close_on_app_exit`, `taskbar`,
`video_compose`, `low_latency` and `audio_bit_rate`. Unknown keys are ignored, so new options are
forward-compatible. Because the block is length-prefixed, values carry none of the shell-escaping
limits of a command line.

On a software guest advertising bit 0, the phone selects `video_codec=h264` and
`video_encoder=remora.x264` for a new Android display. The explicit selection lets the
display and later resizes pass through the link at their requested size. The agent accepts
even dimensions up to 4096 per side. The ImageReader callback converts the latest RGBA image
to I420 with libyuv while x264 compresses the previous picture. The callback releases the
display buffer before handing off the picture. Three native pictures cover conversion,
encoding and a single waiting frame. At 1080 × 2404 they use about 11.1 MiB in total.
If the encoder falls behind, a completed conversion replaces only the waiting picture.
An empty callback leaves the last good picture intact. On resize or shutdown the video
thread joins the callback thread before releasing the pictures.

x264's bitrate modes analyse a half-size copy of every picture first, which took a third of
the encode time. The encoder runs at a constant quantizer instead, and `avc_rate.h` sets it
for each frame from the bits the last three frames cost and the bitrate still owed: finer by
at most 6 a frame, coarser at once, from 18 to 51. The first frame, a key frame and the first
frame after a quarter second without one start no finer than 24. A key frame is sent every
600 frames and sized to fit a fifth of a second of the bitrate. When the picture stops
changing and the stream is within its bitrate, the agent encodes the held picture again,
6 finer each pass, until it reaches 18 or a new picture arrives. `tests/test_avc_rate.c` runs the rate control against a model
encoder.

Only raw pictures can be replaced. The agent sends every encoded frame in order so the
decoder keeps its references. Update the agent and `libremoracpu.so` together. The stream carries
the usual H.264 CONFIG and FRAME records. Each resize starts a new configuration on the
same virtual display. If startup fails or the display stays silent, the agent switches to
platform AVC and fits the display and density within its 2048-pixel limit.

Android 17 apps on Remora's software guest can render through Skia Vulkan
directly, skipping the OpenGL translation step. The HWUI and SwiftShader
patches ship together. Android needs separate graphics and bitmap upload
queues. SwiftShader provides both, and a semaphore one queue waits on can be
signalled by the other. HWUI waits for rendering to complete
before it hands off a buffer because this driver cannot export Android sync
files. The app default applies after boot to regular app UIDs in a Remora
container with guest graphics and the pastel driver. An explicit
`debug.hwui.renderer` still takes precedence. Check the active pipeline with
`adb shell dumpsys gfxinfo PACKAGE` after launching the app.

On that same software path, HWUI sets the Vulkan window's swap interval to
zero. Choreographer still schedules drawing at the display rate. If the
compositor falls behind, Android's BufferQueue can replace a pending frame
with a newer one instead of showing every old frame in sequence. This happens
before encoding, so it preserves the video stream's reference frames. It
doesn't change the swap interval of an app's own OpenGL or Vulkan surface.

To check latency, alternate builds at the same resolution and bitrate. Use a
moving scene with a visible frame counter and a color change on touch down.
Time each tap to the first matching color on the phone, and count distinct
frames. Pause the animation and check that a single tap still updates the
screen. Repeat with an app that draws into its own OpenGL surface before
drawing conclusions about games.

On Android 17 with Remora's software graphics, SurfaceFlinger can copy an opaque
full-screen app directly into this reader. The app and output must be the same
size, with ready fences, linear RGBA buffers and no transform or effect. Skia
still handles overlays, scaling, rotation and color corrections. A graphics trace
shows `RemoraOpaqueCopy` for eligible frames. For a comparison on a test guest,
`adb shell setprop debug.remora.blit 0` disables the copy. Set it to `1` to
restore the default.

The headless primary stays awake. Remora's composer skips drawing device layers
into an unused desktop buffer when software graphics are active. Desktop mirrors
still compose their own output, and frame export still requests a composed primary.
With up to eight logical CPUs, idle SwiftShader workers spin for a shorter time
to leave CPU time for the compositor and encoder. These changes preserve the
requested display size, density and video bitrate.

With `low_latency=true` a new display using `c2.android.avc.encoder` without a frame rate
cap feeds the codec one image at a time. On release it acquires the newest available image,
so a slow encoder can skip intermediate frames and still send the last change on an idle
screen. This path disables automatic repeats, which would hold the single image until its
replacement arrived. Rate-limited streams keep repeats for the final change, and recovery
can still use the codec surface directly if the image transfer fails.

When frames pass through the agent, the reader inherits the encoder surface's CPU read
requirements. For a CPU-readable surface the reader and writer both use RGBA. This lets
VA-API inspect the allocation layout on Intel. Hardware-only surfaces stay opaque.

A cold start with a pinned encoder passes frames through the agent to learn when the first
one arrives. Each frame passed this way reaches the codec in a newly allocated buffer, which
a hardware encoder has to import. Once a hardware encoder has sent its first picture, the
agent ends that codec run and starts the next one with the display attached to the codec's
surface. The client sees a second FORMAT of the same size and a new CONFIG. If no picture
follows, the recovery deadline applies. Software encoders keep the transfer, which hands on
only the newest frame when the encoder falls behind.

A RESIZE that arrives while a codec is being configured cannot interrupt it. The agent
checks for one before the codec's first FORMAT and starts over at the new size.

On a busy computer a codec call can outlive the platform's deadline. The codec then reports
an error from `start()` or `stop()`, and `reset()` reports the same error instead of clearing
it. Before the first picture, the agent repeats the first start once at the same size. Only
a second failure moves on to a smaller size and then to the default encoder. After a picture
has been sent, the agent retries at the same size, up to three errors in a row. A codec that
`reset()` cannot clear is released, and a new instance of the same encoder takes its place.
The display is not detached during a retry. A display without a surface is powered off, and
the app-exit watch could take that for the app having left.

The agent replies `u8 status  u32 sessionId`; a non-zero status is followed by a u16-prefixed UTF-8
reason. On success the connection then *is* the session's control socket: control messages flow
client → agent and device messages agent → client, as records (MIRROR_PROTOCOL.md §3–4).

`list-apps` is a request/response on its own control connection: the ok reply, then one
u32-prefixed UTF-8 blob of `" * Name  pkg"` lines. The connection is done once it is written.

`app-icon` has the same shape, with the options `app=<id>` and `size=<px>` (16 to 512, 192 when
unset) and a PNG of the app's launcher icon for the blob — what a client's launcher needs without
a shell on the device. The in-image agent draws it from the package manager, adaptive icons
composited with the device's mask, the way IconDump draws the desktop app menu's; the host agent
draws the computer's own apps from the desktop's icon theme ([PHONE_APP.md](PHONE_APP.md)). An app
the device does not have is a refusal naming it.

### Video connection

Hello, role `1`, then `u32 sessionId` to attach to that session's video. The video stream of
MIRROR_PROTOCOL.md §2 follows: START, FORMAT, then CONFIG and FRAME records. An agent that cannot
serve it — no such session, an encoder that will not configure — sends END with the reason
instead of just closing.

A video connection closing takes the video down and leaves the session alive, so a client can
reattach without renegotiating; the *control* connection closing ends the session and stops the
encoder with it. That asymmetry preserves the engine's supervision model — kill the client and
everything it owned goes with it, with no host-side reaping.

### Audio connection

Hello, role `2`, then `u32 sessionId`. The agent captures Android's remote submix and encodes opus
(48 kHz stereo); the stream is START, then CONFIG and FRAME records — audio never carries FORMAT.
An unknown session id gets END in place of START. The client treats a failed audio connection as
"no audio", never as a failed mirror.

### Coordinates

Positional control messages carry a point as a **fraction of the frame** the client is showing.
The agent multiplies it by the display's size, read live from `DisplayInfo`. That is correct for
the common case (a `max_size`-capped video is permanently a different size from the display), it
tracks a mid-session resize with no capture-side handshake, and it lets input work on a session
that has no video connection at all — neither side ever needs the other's resolution.

### Session kinds

- **mirror** — the display (`display_id`, default 0) captured into a MediaCodec encoder. Input
  covers touch with full multi-pointer state and the mouse button press/release sequence browsers
  need, scroll, key codes, text with dead-key decomposition, back/screen-on, the status-bar panels,
  and the clipboard both ways. The encoder is chosen by name or type, sized within the codec's
  capability constraints, downsized on an error before the first frame, and given a bounded wait
  for first output after an error recovery.

  Capture is an `AUTO_MIRROR` virtual display created at the constrained size and at the source
  display's refresh rate. Requesting that rate matters — left unset, the mirror latches at 60 Hz
  whatever the display is doing. Asking for the constrained size directly is what applies
  `max_size`, so there is no filter and no GL pass between the display and the encoder's input
  surface.

  Measured against the jar-based server it replaced, on Android 17 at 3760×1992 with h265 on the
  VA-API HEVC encoder: 60.06 fps vs 60.12 while scrolling (both at the display cap), 10.20 vs
  10.07 fps on a static screen (both the repeat-frame timer), and 383 ms vs 511 ms to first frame
  — the push and `app_process` spawn that no longer happen.
- **compose** — the display is composed into an RGBA `ImageReader` with `GPU_COLOR_OUTPUT` usage,
  drained and dropped, with a nudge schedule that keeps composition alive. No video connection
  exists: the host encoder serves the pixels (`host_encode`).
- **new-display** — creates a virtual display (`new_display` size/dpi, or the main display's), optionally
  starts `start_app` on it, reflows it when the client sends `RESIZE` (at the density it names, if
  it names one), ends the session when the watched app exits if `close_on_app_exit=true`, and
  destroys the display's content on close. Unless `taskbar=false`, the display has system
  decorations: the status and navigation bars, and a launcher, whose coming to the top is how the
  agent sees the app was left. With `taskbar=false` (the phone app's default) the app is all the
  display shows; the agent keeps the keyboard on the display itself (`DISPLAY_IME_POLICY_LOCAL`),
  and the app was left once the display has no task or its top one is no longer visible, for three
  seconds.
  The agent drives composition itself, because a fresh display composes nothing until something
  does. `video_compose=true` sends its frames to the host encoder, as compose does.

Sessions are independent and concurrent (main mirror, PIP, any number of app windows). The agent
owns encoder lifecycles and tears a session down when its control connection closes.

## Client integration

`MirrorSession` connects by opening the forward tunnel, sending the hello and role, and making the
session request — no jar push, no `app_process` spawn, no `CLASSPATH`. It distinguishes *absent*
from *unhappy*: no connection or no `RMRA` magic means the image has no agent, and the mirror
refuses with the rebuild message above; an agent that answers and then declines a session is
reported with the agent's own reason (`the agent declined the session: …`).

For an IPv4 ADB connection, the container's `fwd` helper bridges to the daemon
on IPv6 loopback. Both TCP connections use `TCP_NODELAY` for short interactive
writes. Each direction keeps its own bounded queue, so a full send queue can
pause that direction while replies continue the other way.

Host-side supervision is unchanged in shape: the same tunnel port range, the same detached and
scoped client process. Stale device-side sessions are not a category — the agent reaps a session
when its control connection closes. Forwards left behind by a killed client are swept: each session
holds a lock file for its port, and a forward whose lock is free is removed.
