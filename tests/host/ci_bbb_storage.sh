#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
server="$PWD/pkg/services/filesystem/ext4/server/src"
lib="$PWD/pkg/services/filesystem/ext4/contrib"
python3 tools/run/mk_bbb_data.py "$temp/data.ext4" --size-mib 16
if python3 tools/run/mk_bbb_data.py "$temp/data.ext4" 2>/dev/null; then
    echo "Image builder overwrote an existing partition" >&2
    exit 1
fi
flags=(-DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_DEBUG_PRINTF=0 -isystem "$lib/include")
(cd "$temp" && "${CC:-cc}" -std=gnu11 -O2 "${flags[@]}" -include stdio.h -c "$lib"/src/*.c)
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -O2 "${flags[@]}" -iquote "$server" \
    tests/host/bbb_storage_test.cc "$temp"/*.o -o "$temp/test"
"$temp/test" "$temp/data.ext4" "$temp/result.ext4"
e2fsck -fn "$temp/result.ext4"
