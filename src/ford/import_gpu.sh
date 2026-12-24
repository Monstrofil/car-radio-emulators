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
cat > "$new/ORIGIN" <<END
An unchanged copy of the directory emu/vp4r/gpu of this project: the renderer of
the VP4R machine. Do not edit it here; ../import_gpu.sh takes a new one.

commit  $commit ($(git -C "$from" log -1 --format=%cs "$commit"))
        of the VP4R work, which may not be published yet
tree    $(git -C "$from" rev-parse "$commit:emu/vp4r/gpu")

The second number is git's hash of the content alone. To check this copy without
that commit, in the repository's root:
    git rm -q --cached src/ford/gpu/ORIGIN
    git write-tree --prefix=src/ford/gpu/
    git reset -q src/ford/gpu/ORIGIN
END
chmod 755 "$new"
rm -rf "$here/gpu"
mv "$new" "$here/gpu"
trap - EXIT
