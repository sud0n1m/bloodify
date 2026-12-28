#!/bin/bash
# Makes the workspace that is built on Linux: out/linux/tree. It is this repository, with three things put right for Linux
# that can't be said in one set of manifests for both systems:
#   - Blood's own packages stand in it as members (the very files package.lock names). As a package fetched from outside,
#     Blood 0.0.23's `ui` does not build on Linux: its inline assembly is refused there (Blood's issue #229).
#   - `ui` gets linux/ui.patch: pictures from the GPU, the mouse's other buttons, signs drawn as shapes, moving the window.
#   - `visuals.metal` is the one in visuals/linux, over wgpu instead of Metal.
# Nothing in it is edited by hand: every run makes it anew, and keeps only the cache of what was compiled.
set -euo pipefail
cd "$(dirname "$0")/.."; root=$PWD
export PATH="$HOME/.blood/bin:$PATH"
tree=out/linux/tree; new=out/linux/tree.new; deps=out/linux/deps; wgpu=$deps/wgpu-native
mkdir -p out/linux; exec 9> out/linux/lock; flock 9 # two at a time would build one tree
[ "$(uname -sm)" = "Linux x86_64" ] || { echo "this is for Linux on x86_64"; exit 1; }
command -v blood > /dev/null || { echo "Blood 0.0.23 is needed: https://github.com/anomalyco/blood"; exit 1; }
case "$(blood --version)" in *0.0.23*) ;; *) echo "Blood 0.0.23 is needed, this is $(blood --version)"; exit 1;; esac

# wgpu-native: WebGPU over Vulkan, the build Blood 0.0.23 is written for, checked against the sum it was tested with.
if [ ! -f $wgpu/lib/libwgpu_native.so ]; then
  mkdir -p $deps; zip=$deps/wgpu.zip
  curl -fL --proto '=https' --max-time 300 -o $zip https://github.com/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-x86_64-release.zip
  echo "95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a  $zip" | sha256sum -c --quiet
  rm -rf $wgpu.new; mkdir $wgpu.new; bsdtar -xf $zip -C $wgpu.new; rm -f $wgpu.new/lib/*.a $zip; rm -rf $wgpu; mv $wgpu.new $wgpu
fi

# Blood's packages, from its own store of checked ones.
store=${XDG_CACHE_HOME:-$HOME/.cache}/blood/v1/pkgs
names=$(awk '$1=="hash:"{gsub(/"|blake3:/,"",$2);h=$2} $1=="path:"{gsub(/"/,"",$2);print $2"="h}' package.lock | sort)
for p in $names; do [ -d "$store/${p#*=}" ] || { blood pkg fetch; break; }; done

rm -rf $new; mkdir -p $new
git ls-files -co --exclude-standard | grep -Ev '^(docs|linux|app/panel|visuals/page|visuals/metal)/' | while read -r f; do [ -f "$f" ] && printf '%s\0' "$f"; done | tar --null -T - -cf - | tar -xf - -C $new
mkdir -p $new/visuals/metal; cp visuals/linux/* visuals/metal/metal_tests.blood $new/visuals/metal/
mkdir -p $new/visuals/metal/third_party/webgpu $new/visuals/metal/lib; cp $wgpu/include/webgpu/*.h $new/visuals/metal/third_party/webgpu/; cp $wgpu/lib/libwgpu_native.so $new/visuals/metal/lib/
for p in $names; do
  at="$new/${p%%=*}"; mkdir -p "$at"; cp -r "$store/${p#*=}/." "$at"; chmod -R u+w "$at"
  find "$at" -name '*_tests.blood' -delete; sed -i '/test_deps:/d; /marks: \[.*\.Test/d; s/, exclude: \["[^]]*_tests.blood"\]//' "$at/package.blood"
done
find $new -name package.blood -exec sed -i 's/, source: \.Blood//; s/, allow_callbacks: \[[^]]*\]//' {} +
rm $new/package.lock
{ echo 'Workspace {'; echo '    members: ['
  sed -n 's/.*members: \[\(.*\)\].*/\1/p' workspace.blood | tr ',' '\n' | sed 's/[ "]//g' | grep -Ev '^(app/panel|visuals/page)$' | sed 's/.*/        "&",/'
  for p in $names; do echo "        \"${p%%=*}\","; done
  echo '    ]'; echo '    toolchain: "0.0.23"'; echo '}'; } > $new/workspace.blood

ui=$new/pkg/ui
mkdir -p $ui/linux/third_party/webgpu; cp $wgpu/include/webgpu/*.h $ui/linux/third_party/webgpu/
patch -s -d $ui -p1 < linux/ui.patch; cp linux/signs_linux.h $ui/linux/
mkdir $ui/linux/lib; cp $wgpu/lib/libwgpu_native.so $ui/linux/lib/
sed -i "s|ld_flags: .\"-L/usr/local/lib\", \"-Wl,-rpath,/usr/local/lib\".|lib_dirs: [\"linux/lib\"]|; s|\"-I/usr/local/include\"|\"-DUI_LINUX_HAS_WGPU=1\"|" $ui/package.blood

# A manifest may not say where a program looks for its libraries, so the C compiler Blood is handed says it: beside the
# installed program first, then here, for tests.
{ echo '#!/bin/sh'; echo "exec clang -Wno-unused-command-line-argument '-Wl,-rpath,\$ORIGIN/../lib' '-Wl,-rpath,$root/$wgpu/lib' \"\$@\""; } > out/linux/cc; chmod +x out/linux/cc

[ -d $tree/.blood ] && mv $tree/.blood $new/.blood
rm -rf $tree; mv $new $tree
echo "$root/$tree"
