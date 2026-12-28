# Bloodify on Omarchy

Progress log and notes for the Linux port. Based on upstream 0.2.2 (`033a371`), branch `omarchy-port`, Blood 0.0.23.
Written for and tried on Omarchy (Arch, Hyprland, PipeWire) on x86_64 with Intel graphics. Nothing else has been tried.

## Build, install, start

    linux/install.sh          # build, and install for this user
    linux/install.sh build    # only build, into out/linux/app
    linux/install.sh remove   # uninstall; library and settings stay

Then "Bloodify" in the launcher, or `bloodify` in a terminal. The installer needs no root and stops with a list of package
names if something is missing; on this Omarchy nothing was. Blood 0.0.23 is expected in `~/.blood`.

| What | Where |
| --- | --- |
| Program, icons, licences | `~/.local/share/bloodify-app`, link in `~/.local/bin/bloodify` |
| Launcher entry | `~/.local/share/applications/bloodify.desktop`, icons in `~/.local/share/icons/hicolor` |
| Settings, last library | `~/.local/share/bloodify` |
| Covers, heard songs | `~/.cache/bloodify` |
| Sign-in | the desktop's keyring; with no keyring, in memory until Bloodify ends, never on the disk |

## How the Mac's parts were replaced

The Mac sources stay where they are. Each package that calls the system has a `linux/` folder beside its `mac/` folder, and
its manifest picks one. `env.sh` and `linux/prepare.sh` make a derived source tree in `out/linux/tree`, where the Linux files
and a patched copy of Blood's window toolkit (`linux/ui.patch`) are put in place. The `blood` in `env.sh` runs in that tree.

| Mac | Linux |
| --- | --- |
| NSURLSession | libcurl, HTTPS and WebSocket |
| Keychain | libsecret |
| Core Audio output | PulseAudio client library, served by PipeWire |
| Audio process tap (visuals and equalizer with Soloist) | PipeWire |
| AVFoundation (local files) | FFmpeg |
| Metal | Vulkan, through wgpu-native; the visuals' shaders are translated |
| Now Playing, media keys | MPRIS |
| Open panel, Finder | desktop portal, the file manager's D-Bus interface |
| SF Symbols | Phosphor Icons, as a small font (`linux/signs.py`) |
| ⌘ | Ctrl; F11 is full screen, Ctrl+O adds a folder |

## Log (all 2026-12-28)

1. Cloned, Blood installed in the home folder, baseline taken: pure Blood packages passed, everything touching macOS did not build.
2. Network, keyring, sound, files (`cb912f8`).
3. Spotify's Soloist, wording (`4a36808`).
4. Visuals over Vulkan, toolkit patch, icons (`fa4dc03`).
5. MPRIS, one instance, portal, clipboard, XDG folders, keys (`d499c55`).
6. Visuals shown inside the window, PulseAudio programs heard by the tap, installer (`03f8583`).
7. Installed here and run once on the real desktop and sound card.

## Tests

Blood's suites on Linux:

| Suite | Passed |
| --- | --- |
| vorbis | 23 of 23 |
| librespot | 25 of 25 |
| soloist | 5 of 5 |
| sound, sound/tone | 31 of 31, 4 of 4 |
| visuals, visuals/metal (on the GPU) | 35 of 35, 9 of 9 |
| app/wire, app/bloodify | 6 of 6, 54 of 54 |
| app | 62 of 63; the other one tests the log of `app/engine`, which is not ported |

- `librespot/fake/test.sh` against the pretended Spotify: every check ok, among them that an account without Premium is refused.
- `soloist/fake/test.sh` against a pretended Soloist: 20 of 20.
- Spotify's own Linux archive of Soloist was downloaded and accepted by the installer code. It was not started.
- In a sealed desktop (headless sway, own PipeWire, own D-Bus): window, local library with covers, playing, MPRIS, menus, keys,
  clipboard, folder chooser, show in the file manager, second start, all five visuals, resize, scale 1, 1.5 and 2, hidden window, full screen.
- On the real Hyprland session: started through the launcher entry, played a test file on the real output, MPRIS answered,
  a second start brought the window forward, quit cleanly.

Measured in the sealed desktop with a window of 1280 x 820 at scale 2: about 1 % of one core while playing, 6 % with a visual,
66 to 97 MB of memory (PSS).

## Not verified

- **Signing in to Spotify and playing its songs.** Only the pretended Spotify was used. The real one needs a Premium account's owner.
- **Real Soloist** playing, and the visuals and equalizer listening to it. The tap was tried with other programs.
- **The Mac build.** The Mac code paths were kept, but there was no Mac here to build them on.
- Other distributions, compositors and graphics cards.

## Known gaps

- `app/engine`, `app/panel` (Pi Roam) and `app/bloodify/realtest` (window tests) remain Mac only.
- Colour emoji in names show as gaps.
- Closing the window quits; there is no background mode.
- A second start raises the running window on Hyprland only.
- MPRIS has play, pause, next, previous and seek, but not volume, shuffle or loop.
- Soloist's Linux download carries no signature to check. Trust rests on HTTPS from Spotify.
- Without a sign-in, a search keeps spinning: it only asks Spotify. The code is upstream's and the same on the Mac.
  The search inside "On This Computer" does find local songs.
- The edges of the drop on the welcome page are slightly jagged.
