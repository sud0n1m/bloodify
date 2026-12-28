#!/bin/bash
# linux/install.sh          builds Bloodify and puts it among this person's programs, launcher entry and icon too
# linux/install.sh build    only builds, into out/linux/app
# linux/install.sh remove   takes the program away again; its library, settings and kept songs stay where they are
#
# Nothing outside the home folder is touched, and nothing needs root.
set -euo pipefail
cd "$(dirname "$0")/.."; root=$PWD; what=${1:-install}
data=${XDG_DATA_HOME:-$HOME/.local/share}; bin=$HOME/.local/bin
to=$data/bloodify-app; entry=$data/applications/bloodify.desktop; icons=$data/icons/hicolor
sizes="48 64 128 256 512"

tell_desktop() {
  command -v update-desktop-database > /dev/null && update-desktop-database -q "$data/applications" || true
  # Only where there is a cache already does anyone look for one.
  [ -f "$icons/icon-theme.cache" ] && command -v gtk-update-icon-cache > /dev/null && gtk-update-icon-cache -qtf "$icons" || true
}
if [ "$what" = remove ]; then
  if [ "$(readlink "$bin/bloodify" 2> /dev/null)" = "$to/bin/bloodify" ]; then rm "$bin/bloodify"; fi
  rm -rf "$to"; rm -f "$entry"; for s in $sizes; do rm -f "$icons/${s}x$s/apps/bloodify.png"; done
  tell_desktop; echo "Bloodify is removed. Its library and settings are still in $data/bloodify, kept songs in ${XDG_CACHE_HOME:-$HOME/.cache}/bloodify."; exit
fi
[ "$what" = install ] || [ "$what" = build ] || { sed -n 2,4p "$0"; exit 2; }

need=""
command -v clang > /dev/null || need="$need clang"
for p in libcurl:curl libsecret-1:libsecret libpulse:libpulse libpipewire-0.3:libpipewire libsystemd:systemd-libs libavformat:ffmpeg wayland-client:wayland xkbcommon:libxkbcommon fontconfig:fontconfig; do
  pkg-config --exists "${p%%:*}" || need="$need ${p##*:}"
done
[ -z "$need" ] || { echo "Missing packages (Arch names):$need"; exit 1; }

# shellcheck source=../env.sh
. ./env.sh
new=out/linux/app; rm -rf $new; mkdir -p $new/bin $new/lib $new/share/fonts $new/share/icons
(cd "$BLOODIFY_TREE"; command blood build --release bloodify.main -o "$root/$new/bin/bloodify")
cp "$BLOODIFY_TREE/visuals/metal/lib/libwgpu_native.so" $new/lib/
cp app/bloodify/fonts/*.ttf app/bloodify/fonts/*.txt $new/share/fonts/
{ cat NOTICE; for f in LICENSE librespot/NOTICE vorbis/NOTICE app/bloodify/NOTICE linux/NOTICE app/bloodify/fonts/*-OFL.txt app/bloodify/fonts/*-MIT.txt licenses/*; do printf '\n\n======== %s ========\n\n' "$f"; cat "$f"; done; } > $new/share/NOTICES.txt

# The icon is drawn by a program of its own, once.
icon=out/linux/icon.png
if [ ! -f $icon ]; then (cd "$BLOODIFY_TREE"; command blood build --release bloodify.icon.main -o "$root/out/linux/icon" && "$root/out/linux/icon" "$root/$icon"); fi
for s in $sizes; do
  if command -v magick > /dev/null; then magick $icon -filter Lanczos -resize ${s}x$s -strip $new/share/icons/$s.png
  elif [ $s = 512 ]; then cp $icon $new/share/icons/$s.png; fi
done
[ "$what" = install ] || { echo "$new  $(du -sh $new | cut -f1)"; exit; }

mkdir -p "$bin" "$data/applications"
if [ -e "$bin/bloodify" ] && [ "$(readlink "$bin/bloodify")" != "$to/bin/bloodify" ]; then echo "$bin/bloodify is something else; it stays, and nothing is installed"; exit 1; fi
# One that runs keeps the files it has open.
rm -rf "$to.new" "$to.old"; cp -r $new "$to.new"; [ ! -e "$to" ] || mv "$to" "$to.old"; mv "$to.new" "$to"; rm -rf "$to.old"
ln -sfn "$to/bin/bloodify" "$bin/bloodify"
for s in $sizes; do [ -f "$to/share/icons/$s.png" ] && install -Dm644 "$to/share/icons/$s.png" "$icons/${s}x$s/apps/bloodify.png"; done
cat > "$entry" <<D
[Desktop Entry]
Type=Application
Name=Bloodify
GenericName=Music Player
Comment=Play Spotify and the songs on this computer
Exec="$to/bin/bloodify"
Icon=bloodify
Terminal=false
Categories=AudioVideo;Audio;Player;Music;
Keywords=spotify;music;player;visualizer;
StartupWMClass=bloodify
StartupNotify=true
D
tell_desktop
echo "Bloodify is installed ($(du -sh "$to" | cut -f1)). Start it from the launcher, or with: bloodify"
