# source this in the repository.
export PATH="$HOME/.blood/bin:$PATH"
if [ "$(uname -s)" = Linux ]; then
  # Linux builds in a workspace of its own, out/linux/tree (see linux/prepare.sh): `blood` runs there, so an output needs a whole path.
  bloodify_here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
  "$bloodify_here/linux/prepare.sh" > /dev/null || exit 1
  export BLOOD_CC="$bloodify_here/out/linux/cc" BLOODIFY_TREE="$bloodify_here/out/linux/tree"
  blood() { (cd "$BLOODIFY_TREE" && command blood "$@"); }
else
  # Blood, and one Xcode for its compiler and linker (the SDK of the command line tools is newer than Xcode's linker).
  export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
  export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
fi
