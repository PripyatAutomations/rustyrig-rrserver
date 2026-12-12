# RustyRig on macOS — split-repository port (experimental)

**Status, December 2026:** the native `librustyaxe` CoreAudio module now has a
macOS CI smoke build. The complete client and server have **not** yet been
built or launched on a Mac. This guide supersedes the pre-split
`rustyrig-fw`/Darwin-profile instructions.

## Scope

Client and server are both targets. The shared `librustyaxe-coreaudio.so`
module implements S16 interleaved PCM input/output through AudioQueue, with
device discovery by CoreAudio UID. The server remains responsible for all
transmit permissions, PTT gating, TLS and authenticated remote access.
A successful sound-device open never authorizes TX.

The early port prioritizes the client UI, receiver-only server, remote
connection, audio device enumeration and receive audio. CAT, serial/PTY,
physical TX, bundling, codesigning and notarization need separate validation.

## Prerequisites

Install Xcode Command Line Tools (`xcode-select --install`) and Homebrew.
For a first source build:

```sh
brew install make pkgconf glib gtk+3 openssl@3 ncurses sqlite \
  wslay curl jq gstreamer gst-plugins-base gst-plugins-good
export PATH="$(brew --prefix)/opt/make/libexec/gnubin:$(brew --prefix)/bin:$PATH"
export PKG_CONFIG_PATH="$(brew --prefix)/opt/openssl@3/lib/pkgconfig:$(brew --prefix)/lib/pkgconfig"
gmake --version
clang --version
```

Check out the **split** repositories, not the old monorepo:

```sh
mkdir rustyrig-macos && cd rustyrig-macos
for repo in librustyaxe librrprotocol librustyrig rustyrig-client rustyrig-rrserver; do
  git clone "https://github.com/PripyatAutomations/$repo.git"
done
```

The native audio module smoke target is independent of the remaining
Linux-oriented top-level library linker rules:

```sh
cd librustyaxe
gmake macos-coreaudio-smoke CC=clang
otool -L build/audio/librustyaxe-coreaudio.so
cd ..
```

Do **not** treat this smoke target as proof of a complete installation.
Building and installing the remaining libraries in dependency order and
linking both executables against Darwin Mach-O dylibs are ongoing porting
tasks. Until a full build workflow passes, manual builds may fail; preserve
the **first** compiler/linker error rather than invoking `gmake -i`.

## Louis's first hardware validation

Once the complete client and server binaries are available:

1. Confirm `rrclient --help` and `rrserver --help` run on the tester's Mac.
2. Check `otool -L` and loading of the GTK frontend and CoreAudio module.
3. Check CoreAudio capture/playback device discovery, permissions, and
   receive-only audio at 16 and 48 kHz.
4. Connect a macOS client to a known Linux rrserver, then connect a Linux
   client to a receive-only macOS rrserver.
5. Verify reconnects, certificates, recording, chat and server shutdown.
6. Leave physical PTT/TX and radio keying disabled until separately tested.

Report Apple Silicon versus Intel, macOS version, `uname -a`, `brew --prefix`,
the first full failing command and output, and `otool -L` results.
Do not place credentials or TLS private keys in public issue logs.

## Distribution

The initial test artifacts should be **unsigned, explicitly experimental**
macOS builds. A relocatable `.app` for the GTK client and a packaged server
service/CLI are later milestones; avoid promising signing or notarization
before the native build and runtime checks pass.
