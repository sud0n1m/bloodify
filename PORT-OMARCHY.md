# Bloodify on Omarchy

Progress log and notes for the Linux port. Based on upstream 0.2.2 (`033a371`), branch `omarchy-port`, Blood 0.0.23.
Written for and tried on Omarchy (Arch, Hyprland, PipeWire) on x86_64 with Intel graphics. Nothing else has been tried.

`main` of the fork has everything, in this order: upstream's Bloodify, the port to Omarchy, and what upstream doesn't have
(playing on another device, and Spotify's DJ). The branch `omarchy-port` stops after the port.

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
| Metal | Vulkan, through wgpu-native; the visuals, written in WGSL, run as they are |
| Now Playing, media keys | MPRIS |
| Open panel, Finder | desktop portal, the file manager's D-Bus interface |
| SF Symbols | Phosphor Icons, as a small font (`linux/signs.py`) |
| ⌘ | Ctrl; F11 is full screen, Ctrl+O adds a folder |

## Log (all 2026-12-28)

1. Cloned, Blood installed in the home folder, baseline taken.
2. Network, keyring, sound, files (`cb912f8`).
3. Spotify's Soloist, wording (`4a36808`).
4. Visuals over Vulkan, toolkit patch, icons (`fa4dc03`).
5. MPRIS, one instance, portal, clipboard, XDG folders, keys (`d499c55`).
6. Visuals shown inside the window, PulseAudio programs heard by the tap, installer (`03f8583`).
7. Installed here and run once on the real desktop and sound card.
8. Play on another device (Spotify Connect), below.

## Playing on another device

Not in upstream. Press D, or the loudspeaker sign in the player bar, and choose. Bloodify is the remote then: no song comes
through this computer, so it also works for accounts that Spotify gives no songs to here.

- The device gets the song and up to 499 that follow, and goes on by itself when Bloodify is closed.
- The queue stays Bloodify's. Songs added at its end reach the device at once; any other change of the order is put right
  when the next song begins.
- The volume slider is the device's. This computer's own volume is kept apart, and comes back with it.
- What somebody else starts there is shown, and next and previous are the device's own then.
- The equalizer and the visuals don't work on its sound, and files on this computer can't go there.
- Only devices that Spotify lists for the account are shown: switched on, and used with that account before.

The code is `app/bloodify/far.blood`; the commands were in `librespot/connect.blood` already.

## Spotify's DJ

Not in upstream. The DJ is a playlist that is empty at Spotify; whoever plays it asks a session for five songs at a time, with
what the DJ says as text. How that goes is not documented by Spotify; it was taken from other open players' published work.

- On another device Bloodify sends the start that Spotify's own app sends. The device then plays and speaks by itself, and next is
  the device's. If it hasn't begun after 15 seconds, it gets the songs as a plain list.
- On this computer the songs are played, without the voice, and more are asked for before they run out.

## Tests

Blood's suites on Linux:

| Suite | Passed |
| --- | --- |
| vorbis | 23 of 23 |
| librespot | 27 of 27 |
| soloist | 5 of 5 |
| sound, sound/tone | 31 of 31, 4 of 4 |
| visuals, visuals/metal (on the GPU) | 35 of 35, 9 of 9 |
| app/wire, app/bloodify | 6 of 6, 59 of 59 |
| app | 67 of 68; the other one tests the log of `app/engine`, which is not ported |

- One test in app/bloodify, "a file that is gone is told", also wants a local file to begin within 100 ms. Here that sometimes takes 100 to 190 ms, so it
  fails now and then, before and after step 8 alike.
- `librespot/fake/test.sh` against the pretended Spotify: every check ok, among them that an account without Premium is refused.
- Another device: a loudspeaker in the pretended Spotify (`FAKE_SPEAKER=1`). Play, pause, resume, seek, volume, add to the queue, next,
  a changed order, a song skipped on the loudspeaker itself, back to this computer, refused here and played there, a loudspeaker that
  refuses, Bloodify opened again while it plays, and from a pretended Soloist to the loudspeaker and back.
- The DJ against the pretended Spotify: here, on a loudspeaker that can do it (`FAKE_SPEAKER_DJ=1`), and on one that can't.
- `soloist/fake/test.sh` against a pretended Soloist: 20 of 20.
- Spotify's own Linux archive of Soloist was downloaded and accepted by the installer code. It was not started.
- In a sealed desktop (headless sway, own PipeWire, own D-Bus): window, local library with covers, playing, MPRIS, menus, keys,
  clipboard, folder chooser, show in the file manager, second start, all five visuals, resize, scale 1, 1.5 and 2, hidden window, full screen.
- On the real Hyprland session: started through the launcher entry, played a test file on the real output, MPRIS answered,
  a second start brought the window forward, quit cleanly.

Measured in the sealed desktop with a window of 1280 x 820 at scale 2: about 1 % of one core while playing, 6 % with a visual,
66 to 97 MB of memory (PSS).

## Not verified

- **Playing Spotify's songs on this computer.** Only the pretended Spotify was used. Signing in works with a real account.
- **Real devices by Spotify Connect other than a WiiM.** That one works; the tests used only the pretended loudspeaker.
- **The DJ's voice on devices other than a WiiM.** On a WiiM, with a real account, the DJ plays and talks between songs.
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
