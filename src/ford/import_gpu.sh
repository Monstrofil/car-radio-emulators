#!/bin/sh
# Take the SGX renderer from the VP4R machine, unchanged: gpu/ is not edited
# here, fixes belong in emu/vp4r/gpu.
#
#   import_gpu.sh COMMIT [REPOSITORY]
set -e
here=$(cd "$(dirname "$0")" && pwd)
from=${2:-$here}
commit=$(git -C "$from" rev-parse --verify "$1^{commit}")
new=$(mktemp -d "$here/gpu.XXXXXX")
trap 'rm -rf "$new"' EXIT
git -C "$from" archive "$commit:emu/vp4r/gpu" | tar -x -C "$new"
echo "emu/vp4r/gpu of commit $commit, unchanged: see ../import_gpu.sh" > "$new/ORIGIN"
chmod 755 "$new"
rm -rf "$here/gpu"
mv "$new" "$here/gpu"
trap - EXIT
