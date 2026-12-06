# Milla

[![CI](https://github.com/Destiouj/milla-v/actions/workflows/ci.yml/badge.svg)](https://github.com/Destiouj/milla-v/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Destiouj/milla-v)](https://github.com/Destiouj/milla-v/releases)
[![License: MIT](https://img.shields.io/github/license/Destiouj/milla-v)](LICENSE)

[![Signing](https://img.shields.io/badge/Code%20Signing-Ed25519--PostQuantum-green)](BINARY_SIGNING.md)

**Milla** is a **Mac OS 9 (PowerPC) web browser** forked from [matjam/aura](https://github.com/matjam/aura), built specifically for **Classic Mac OS 9.1–9.2.2** with **embedded QuickTime 6 HTTP/HTTPS media streaming**, **offline `.mov` export**, and **in-app updates**.

> **Plain-HTTP Download Portal (for Mac OS 9 browsers):** **http://os94ever.arph.org/**  
> Hosts Milla `.hqx` / `.sea.bin` installers, `updates.txt` for the in-app updater, `H264 Classic 1.1 "Ocelot"`, `Opus Decoder 1.0`, and an archive of previous builds.

![Aura on Mac OS 9.2.2 showing Wikipedia's Kookaburra article](docs/images/aura-kookaburra.png)

## Why Milla?

Milla targets **Mac OS 9.1 to 9.2.2 on PowerPC** (G3/G4/G5 and QEMU) as a native Classic application:

- **Modern TLS & Web Engine:** Portable C engine (HTML, CSS, layout, rasterizer, Open Transport networking), **Mbed TLS** (TLS 1.3 / 1.2), **QuickJS-ng** for JavaScript, tracker blocking, cookies, and file downloads.
- **In-App Updater & Build Switcher:** Checks `http://os94ever.arph.org/updates.txt` on startup (and in **Preferences → General**), shows the release changelog before updating, and can upgrade or downgrade to any recent build with one click.
- **Direct GitHub Issue Reporting:** **Help → Report a Problem → Post to GitHub...** uploads full 64 KB diagnostic logs straight to `Destiouj/milla-v` via the GitHub REST API without loading GitHub's heavy React UI.

## Streaming Functions (Mac OS 9)

Milla embeds QuickTime 6's `MovieController` directly inside browser tabs for audio/video playback without external players:

- **DASH M4A / MP4 / H.264 Streaming:** Fetches remote `moov` metadata via bounded 512 KB HTTP `Range` requests, flattens fragmented DASH MP4s (`mp4ref.c`), and rewrites them into QuickTime 6 reference movies (`url ` data refs + `mp4a` `wave`/`esds` audio, downgrading explicit HE-AAC to AAC-LC).
- **WebM Opus Audio Streaming:** Demuxes WebM `SimpleBlock` Opus packets into contiguous 50-sample (~1 s) QuickTime chunks decoded in real time by `Opus Decoder 1.0` (`opus-sdec/`, powered by fixed-point `libopus 1.5.2`).
- **Inline `<video>` Playback:** Renders a Play overlay on HTML5 `<video>` elements and streams inline inside the page when clicked.
- **Offline QuickTime `.mov` Export:** Press **Cmd+S** (**File → Save Page As...**) on any loaded stream to export a self-contained QuickTime 6 `.mov` (`'MooV'`/`'TVOD'`) file for offline playback.

### Media Requirements on Mac OS 9

1. **QuickTime 6.0.3** (Mac OS 9.2.2 ships with 5.0.2, which cannot parse MP4/AAC).
2. **H264 Classic 1.1 "Ocelot"** (`H264 Decoder 1.1` + `AVCDecLib` in `System Folder:Extensions`), available on **http://os94ever.arph.org/** or [smithwicks-red/h264-classic](https://github.com/smithwicks-red/h264-classic).
3. **Opus Decoder 1.0** (`Opus Decoder 1.0` in `System Folder:Extensions`) for WebM/Opus audio streams.

## Download & Install

- **From Mac OS 9:** Open **http://os94ever.arph.org/** in IE 5, Netscape, Classilla, or Milla and download `Milla-VERSION.hqx` (BinHex, decode with StuffIt Expander) or `Milla-VERSION.sea.bin` (MacBinary).
- **Already running Milla?** Open **Edit → Preferences → General** and click **Check Now** to update or switch builds in place.
- **GitHub Releases:** [Destiouj/milla-v/releases](https://github.com/Destiouj/milla-v/releases).

Keep `Milla`, `Fonts`, `Licences`, and `aura-roots` together in the same folder (`aura-roots` is required for HTTPS). Milla requires Open Transport with TCP/IP configured.

## Building

```bash
./build.sh
```

Requires Retro68's PowerPC toolchain (`RETRO68` env var or `~/.local/opt/retro68`, built via `toolchain/build.sh`). See [docs/building.md](docs/building.md) for details.

## Code Signing

Milla uses post-quantum secure Ed25519 cryptography to sign all binaries and protect users from malicious updates. See [BINARY_SIGNING.md](BINARY_SIGNING.md) for complete documentation.

**Security Features:**
- Post-quantum Ed25519 signatures
- Verify updates before installation
- Detect tampered binaries
- No plain HTTP downloads (all signed)

**Quick Setup:**
```bash
# Generate signing keys
bash tools/generate-keys.sh

# Sign binaries
python3 tools/sign-build.py sign Milla.hqx output.hqx signing_private.pem

# Verify signatures
python3 tools/sign-build.py verify output.hqx signing_public.pem
```

## Licence & Credits

- Milla / Aura engine: MIT ([LICENSE](LICENSE)).
- Third-party libraries & fonts: QuickJS-ng, Mbed TLS (Apache-2.0), bundled open-source fonts (`assets/fonts/README.md`), and `libopus 1.5.2` (BSD-3-Clause).
- H.264 QuickTime 6 video support and `moov` reference-movie / `mp4a` rewriter (`src/media/mp4ref.c`, based on `H264Stream.c` / `MP4Fix.c`): **Smithwicks** ([smithwicks-red/h264-classic](https://github.com/smithwicks-red/h264-classic)).
