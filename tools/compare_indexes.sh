#!/bin/sh
# Linux. Usage: sh tools/compare_indexes.sh OLD_SOURCE OLD_BUILD NATIVE_BUILD
# Both builds must already contain libdss_core.so. The old one alone uses Boost.
set -eu
here=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
old=$(realpath "$1")
ref=$(realpath "$2")
new=$(realpath "$3")
tmp=$(mktemp -d "$new/replay.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
for mode in ref new; do
    if [ "$mode" = ref ]; then
        includes="$old/include"
        library="$ref"
    else
        includes="$here/include"
        library="$new"
    fi
    test -f "$library/libdss_core.so"
    "${CXX:-c++}" -std=c++17 -O3 -Wall -Wextra -I"$includes" \
        "$here/tests/index_replay.cpp" -L"$library" -ldss_core -pthread -lrt \
        -Wl,-rpath,"$library" -o "$tmp/$mode"
done
for n in 1 2 3 4 5; do
    case "$n" in
        2|4) modes="new ref" ;;
        *) modes="ref new" ;;
    esac
    for mode in $modes; do
        echo "trial $n $mode"
        if [ "$mode" = ref ]; then
            library="$ref"
        else
            library="$new"
        fi
        LD_LIBRARY_PATH="$library" "$tmp/$mode" >"$tmp/$mode.trace"
    done
    cmp "$tmp/ref.trace" "$tmp/new.trace"
    echo "identical bytes $(wc -c < "$tmp/ref.trace")"
done
