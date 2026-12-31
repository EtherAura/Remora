<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="packaging/io.github.EtherAura.Remora.svg">
  <img src="packaging/io.github.EtherAura.Remora.light-scheme.svg" alt="" width="88">
</picture>

# Remora

**Runs Android 16 or 17 (LineageOS) in Docker and opens each app in its own window.**

Android 16 / 17 · Docker · Linux x86_64 · FreeBSD 15 amd64 · Windows (preview) · GPL-3.0

[![CI](https://github.com/EtherAura/Remora/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/EtherAura/Remora/actions/workflows/ci.yml)
[![CodeQL](https://github.com/EtherAura/Remora/actions/workflows/codeql.yml/badge.svg)](https://github.com/EtherAura/Remora/actions/workflows/codeql.yml)
[![Release](https://img.shields.io/github/v/release/EtherAura/Remora)](https://github.com/EtherAura/Remora/releases/latest)

[**Website**](https://agartha.digital/#remora) · [**Download**](https://github.com/EtherAura/Remora/releases/latest) · [**Getting started**](docs/user/Getting-Started.md) · [**User guide**](https://github.com/EtherAura/Remora/wiki) · [**Video**](https://youtu.be/UYBpNMR34Hw)

<img src="docs/workspace.png" alt="The Remora workspace: the Runners page, with the profile Phone running the ready-made image" width="880" />

<sub>The Remora workspace: runners</sub>

| App windows: one per Android app | Mirror window: the whole device |
|:---:|:---:|
| <img src="docs/apps-in-windows.png" alt="Android's Settings, Calculator, Clock and Files, each in a desktop window of its own" width="410" /> | <img src="docs/device-in-a-window.png" alt="The mirror window: the Android home screen of the profile Phone" width="338" /> |

| Image: pick, extend or build | Device: storage, display, network | Settings: image sources, profiles |
|:---:|:---:|:---:|
| <img src="docs/workspace-image.png" alt="The Image page: the active image, Google Play and add-ons, the source build and the image library" width="240" /> | <img src="docs/workspace-device.png" alt="The Device page: data folder, display resolution, networking and system properties" width="240" /> | <img src="docs/workspace-settings.png" alt="The Settings page: image sources and profiles" width="240" /> |

</div>

## Windows preview

**Linux is the supported platform; Windows is a preview.** Details: [Windows](docs/user/Windows.md).

- **Needs:** 64-bit Windows 10 or 11, CPU virtualization enabled in the PC's firmware settings, the
  Windows Hypervisor Platform (the installer turns it on if it is off, then asks for a restart),
  the OpenSSH Client from Windows' optional features, and 6 GB of memory for Remora's Linux guest
  while it runs. No WSL ([What the PC needs](docs/user/Windows.md#what-the-pc-needs)).
- **Installer:** it is not code-signed, so Windows shows "Windows protected your PC" the first time.
  Choose **More info**, then **Run anyway** ([Installing](docs/user/Windows.md#installing)).
- **Works today, in virtual machines:** the published installer was run on clean Windows 10 and
  Windows 11 virtual machines. From there Remora started its own Linux guest, downloaded the
  ready-made Android 17 image, booted it, opened an Android app and connected the mirror window.

Does not work yet, or is not proven:

- Android 17 stopped during boot in an early Windows test, and the cause was never found. It has since booted in the Windows 10 and 11 virtual machines, but is not confirmed on a range of physical PCs. <!-- remora-kg46 -->
- The Linux guest can still fail to start on some PCs. Remora then says at which step. <!-- remora-fnpv -->
- Android draws and encodes video in software, so it is slower than on a Linux PC with a GPU. <!-- remora-1978 -->
- Steady 1080p at 60 frames a second is not confirmed across PCs; one test PC holds 60 in a session of the [phone app](phone/README.md) with its *Session size* set to *Full*, which asks for the phone's own pixels. <!-- remora-1978.6 -->

**If the start fails,** run `.\remora.exe guest diagnose` in PowerShell from the Remora install
directory. Attach the file it writes, `%LOCALAPPDATA%\remora\guest\diagnose.txt`, to a
[new issue](https://github.com/EtherAura/Remora/issues/new/choose). The file can contain folder paths
with your Windows account name, so look through it and replace what should not be public before you
attach it.

## Quick start

1. [Install Remora](docs/user/Installation.md) on Linux, FreeBSD 15 amd64, or Windows 10 or 11.
   FreeBSD connects to a Linux Docker host over SSH. [FreeBSD installation](docs/user/Installation.md#freebsd-15-amd64)
2. Fetch the ready-made Android 17 image. For a remote target, add `--host user@linux-host`.

   ```sh
   remora images fetch --tag remora24:x86_64-public
   ```

3. Run `remora check`, name the image in your profile and deploy:
   [Getting Started](docs/user/Getting-Started.md).

## At a glance

- **Image:** the ready-made Android 17 image is a 716 MB download and takes 2.4 GB in Docker. It
  has no Google apps; [Google Play](docs/user/CLI-Reference.md#optional-google-play) and
  [add-ons](docs/user/Image-Features.md#add-ons-root-arm-translation-and-widevine) are added
  locally.
- **GPU:** NVIDIA, Intel and AMD on Linux; SwiftShader without one, and on Windows
  ([GPU acceleration](docs/user/GPU-Acceleration.md)).
- **Hosts:** this machine, or any Docker host over ssh ([Deploy targets](docs/user/Deploy-Targets.md)).
- **Custom builds:** build LineageOS from source with the features you pick, in about 450 GB of
  disk and 32 GB of RAM ([Building the image](docs/user/Building-the-Image.md)).

[Requirements](docs/user/Requirements.md) · [Feature overview](docs/Overview.md) · [Troubleshooting](docs/user/Troubleshooting.md) · [Contributing](CONTRIBUTING.md) · [Security](SECURITY.md) · [Privacy](PRIVACY.md) · [Discussions](https://github.com/EtherAura/Remora/discussions)

Remora is free and open source. Support it on [Patreon](https://www.patreon.com/EtherAura);
patrons vote on what gets built next at [requests.agartha.digital](https://requests.agartha.digital/).
