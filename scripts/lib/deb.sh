# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# shellcheck shell=bash
#===----------------------------------------------------------------------===#
#
# One file out of a Debian package, on a host with no dpkg. Source it after
# platform.sh; it defines a function and runs nothing.
#
#===----------------------------------------------------------------------===#

# nemo_deb_member <package URL> <package sha256> <member> <member sha256> <out dir> <out name>
# The package is fetched into the directory and checked against its pinned
# hash, the member taken out of it and checked against its own. ar and tar
# read the package (whether its data is xz or zstd), so nothing is installed
# and nothing runs.
nemo_deb_member() {
    local url=$1 deb_sha=$2 member=$3 member_sha=$4 dir=$5 name=$6
    local deb="$dir/$(basename "$url")" out="$dir/$name" work tool
    for tool in curl ar tar; do
        command -v "$tool" >/dev/null || nemo_die "$tool not found ($(nemo_install_hint "$tool"))"
    done
    if [ -f "$out" ] && [ "$(nemo_sha256 "$out")" = "$member_sha" ]; then
        echo "$out is there ($(basename "$url"))"
        return 0
    fi
    mkdir -p "$dir"
    if [ ! -f "$deb" ] || [ "$(nemo_sha256 "$deb")" != "$deb_sha" ]; then
        curl -fsSL "$url" -o "$deb.part"
        [ "$(nemo_sha256 "$deb.part")" = "$deb_sha" ] ||
            { rm -f "$deb.part"; nemo_die "$(basename "$url") is not the package its lock pins"; }
        mv "$deb.part" "$deb"
    fi
    work="$(mktemp -d "${TMPDIR:-/tmp}/nemo-deb.XXXXXX")"
    ( cd "$work" && ar x "$deb" && tar -xf data.tar.* "$member" )
    cp "$work/$member" "$out"
    rm -rf "${work:?}"
    [ "$(nemo_sha256 "$out")" = "$member_sha" ] ||
        { rm -f "$out"; nemo_die "the file in $(basename "$url") is not the one its lock pins"; }
    echo "$out: $(nemo_file_size "$out") bytes, from $(basename "$url")"
}
