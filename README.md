# Bloodify for Omarchy

A Spotify player that runs natively on [Omarchy](https://omarchy.org): your library, lyrics, an equalizer and a full-window visualizer in a 17 MB app. No Electron.

![Bloodify on Omarchy](docs/omarchy.jpg)

This is a fork of [Bloodify](https://github.com/awesamarth/bloodify) by [awesamarth](https://github.com/awesamarth), who wrote the app for the Mac in [Blood](https://blood-lang.org). The fork adds:

- **Omarchy.** The Mac's parts are replaced by Linux ones: Wayland, Vulkan, PipeWire, the desktop's keyring, media keys through MPRIS.
- **Play on another device.** Send the music to a loudspeaker or television with Spotify Connect, and use Bloodify as its remote.
- **Spotify's DJ.** With its voice on a device that supports it, and as a list of its songs everywhere else.

On a Mac, get [the original](https://github.com/awesamarth/bloodify/releases/latest).

> **Unofficial.** Bloodify is not made by, for or with Spotify. It talks to Spotify the way its own apps do, not through a public interface for players. That may break Spotify's terms, it can stop working any day, and what Spotify does with an account that uses it is up to them. Use it at your own risk.

## What you need

- Omarchy on x86_64. It was written and tried on one laptop with Intel graphics; other distributions, compositors and graphics cards are untested.
- Blood 0.0.23, in `~/.blood` ([how to install it](https://blood-lang.org)).
- Spotify Premium for Spotify's songs. Songs on your computer play without an account.

## Install

    git clone https://github.com/sud0n1m/bloodify
    cd bloodify
    linux/install.sh

This builds Bloodify and installs it for your user only, without root. If a package is missing, it stops and names it. Then start **Bloodify** from the launcher, or `bloodify` in a terminal, and click **Sign in with Spotify**. The sign-in happens in your browser, on Spotify's own page.

To update, run `git pull` and `linux/install.sh` again. To uninstall, run `linux/install.sh remove`.

## What it does

- Your playlists and folders, Liked Songs, albums, artists and podcasts; Made for you
- Search from every page
- Make, rename, reorder and delete playlists; add and remove songs; drag and drop; undo with Ctrl Z
- Sort a list by its column titles, and find in it
- A queue you can reorder, shuffle, repeat, song radio
- Play on another device by Spotify Connect
- Spotify's DJ
- Lyrics that follow the song, when Spotify has them; scroll through them, click a line to go there
- A ten-band equalizer with presets
- Songs from folders on your computer: MP3, AAC, ALAC, FLAC, WAV, AIFF
- Media keys, and anything else that speaks MPRIS
- Five visuals that follow the music, and your own: each is one small text file. They contain fast, flashing light

It has no offline downloads. Songs you heard are kept on the disk as Spotify sent them, at most 500 MB, but playing them still needs a connection.

![The visualizer](docs/visualizer.jpg)

![Lyrics](docs/lyrics.jpg)

The library in these pictures is made up. The visualizer and the lyrics were taken on a Mac, by the original's author.

## Playing on another device

Press **D**, or click the loudspeaker in the player bar, and choose. The device plays by itself and Bloodify is its remote, so the music goes on when you close Bloodify. Only devices that Spotify lists for your account are shown.

The equalizer and the visuals don't work on another device's sound, and files on your computer can't be sent there.

If you start the DJ on a device that doesn't take it within 15 seconds, Bloodify sends it the DJ's songs instead, without the voice.

## If your account cannot play here

Spotify is closing the way Bloodify gets songs, account by account. Every player built on librespot has [the same problem](https://github.com/librespot-org/librespot/issues/1649). On an account it has reached, you can sign in and see your library, but Spotify's songs don't play on this computer, even with Premium. It isn't a ban, and Spotify's own apps keep working.

There are two ways around it:

- **Play on another device**, as above. The songs don't come through this computer then.
- **Settings › Spotify's player.** Songs then play through [Spotify Soloist](https://developer.spotify.com/documentation/soloist), Spotify's own small player, beside Bloodify. It needs Premium and a free key from [Spotify's page](https://developer.spotify.com/dashboard/soloist); Bloodify leads you through it. On Linux this has not been tried with the real Soloist yet.

## Keys

| | |
| --- | --- |
| Space | play and pause |
| Ctrl ← Ctrl → | the song before, the next song |
| ← → | 5 seconds back, 5 on |
| Ctrl ↑ Ctrl ↓ | louder, quieter |
| Ctrl K | every command, every playlist |
| Ctrl L or / | search |
| Ctrl F | find in this list |
| V | the visualizer, and back |
| L Q E P | lyrics, queue, equalizer, now playing |
| D | play on another device |
| S R M | shuffle, repeat, mute |
| A | add the song to a playlist |
| Ctrl N | new playlist |
| Ctrl O | add a folder of songs |
| Ctrl [ Ctrl ] | back, forward; the side buttons of a mouse too |
| Ctrl Z Ctrl Shift Z | undo, redo |
| Ctrl 1 Ctrl 3 Ctrl 4 | Home, Liked Songs, On This Computer |
| Ctrl + Ctrl − Ctrl 0 | larger, smaller, as it was |
| F11 | full screen |
| ? | all keys |

## What is kept, and where

- The sign-in is in your desktop's keyring. Your password never reaches the app.
- Settings and your library's last state: `~/.local/share/bloodify`
- Covers and heard songs: `~/.cache/bloodify`

There are no statistics and no trackers. The app talks to Spotify's servers only.

To remove everything: sign out in Settings, run `linux/install.sh remove`, and delete those two folders.

## How well it is tested

The port passes Blood's test suites, apart from one test of a part that wasn't ported and one timing test that fails now and then. It was also run against a pretended Spotify, loudspeaker and DJ. With a real account, signing in, playing on a WiiM by Spotify Connect, and Spotify's DJ are confirmed to work, and the DJ talks between songs on the WiiM. Playing Spotify's songs on the computer itself and the real Soloist are not verified yet, and whether the DJ talks on devices other than a WiiM is not known. [PORT-OMARCHY.md](PORT-OMARCHY.md) has the details, the known gaps, and how the Mac's parts were replaced.

## How it is put together

[app/bloodify](app/bloodify/README.md) tells how the app works. The parts are packages of their own: [librespot](librespot/README.md) (Spotify), [vorbis](vorbis/README.md) (the decoder), [sound](sound/README.md) (speaker, equalizer, local files) and [visuals](visuals/README.md).

`main` has everything. The branch `omarchy-port` is the port alone, without the other additions.

## Licence and thanks

MIT, see [LICENSE](LICENSE). Bloodify is by [awesamarth](https://github.com/awesamarth/bloodify). The Spotify part is a rewrite of [librespot](https://github.com/librespot-org/librespot) and learned from [Spotifast](https://github.com/crmne/spotifast), [Psst](https://github.com/jpochyla/psst) and [SpotifyScraper](https://github.com/AliAkhtari78/SpotifyScraper). [NOTICE](NOTICE) and [linux/NOTICE](linux/NOTICE) name everything it is built from.

Spotify is a trademark of Spotify AB.
