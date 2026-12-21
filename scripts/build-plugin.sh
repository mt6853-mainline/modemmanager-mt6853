#!/bin/sh
set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
output=${OUTPUT:-$root/build}
source=${MM_SOURCE:-}
headers=${MM_HEADERS:-}
alsa_sysroot=${ALSA_SYSROOT:-/}
compiler=${CC:-cc}
gdbus_codegen=${GDBUS_CODEGEN:-gdbus-codegen}

if [ -z "$source" ] || [ -z "$headers" ]; then
    echo "usage: MM_SOURCE=/path/to/ModemManager MM_HEADERS=/path/to/header-sysroot $0" >&2
    exit 1
fi

test -r "$source/src/mm-plugin.h"
test -r "$headers/usr/include/libmm-glib/libmm-glib.h"
test -r "$alsa_sysroot/usr/include/alsa/asoundlib.h"
gdbus_codegen=$(command -v "$gdbus_codegen")

mkdir -p "$output"

(cd "$output" && "$gdbus_codegen" \
    --generate-c-code pecm30-ims-dbus-generated \
    --c-namespace Pecm30Dbus \
    --glib-min-required 2.72 \
    "$root/packaging/org.freedesktop.ModemManager1.Modem.Pecm30.Ims.xml")

if [ "$alsa_sysroot" = "/" ] && command -v pkg-config >/dev/null 2>&1 &&
   pkg-config --exists glib-2.0 gio-2.0 gudev-1.0; then
    glib_cflags=$(pkg-config --cflags glib-2.0 gio-2.0 gudev-1.0)
else
    glib_cflags="-I$alsa_sysroot/usr/include/glib-2.0 -I$alsa_sysroot/usr/lib/glib-2.0/include -I$alsa_sysroot/usr/include/gudev-1.0"
fi

common_flags="-O2 -Wall -Wextra -Werror -Wno-unused-parameter -ffile-prefix-map=$root=."
include_flags="-I$output -I$root/src -I$source/src -I$source/src/plugins -I$source/libmm-glib -I$source/src/kerneldevice -I$source/libqcdm/src -I$headers/usr/include -I$headers/usr/include/ModemManager -I$headers/usr/include/libmm-glib -I$alsa_sysroot/usr/include $glib_cflags"

if [ "$alsa_sysroot" = "/" ]; then
    link_flags="-lasound"
else
    alsa_library=
    for candidate in \
        "$alsa_sysroot/usr/lib/libasound.so" \
        "$alsa_sysroot/usr/lib/aarch64-linux-gnu/libasound.so"; do
        if [ -e "$candidate" ]; then
            alsa_library=$candidate
            break
        fi
    done
    if [ -z "$alsa_library" ]; then
        echo "cannot find libasound.so under $alsa_sysroot" >&2
        exit 1
    fi
    link_flags=$alsa_library
fi

set -- \
    "$output/pecm30-ims-dbus-generated.c" \
    "$root/src/mm-plugin-pecm30.c" \
    "$root/src/mm-bearer-pecm30.c" \
    "$root/src/mm-sms-pecm30.c" \
    "$root/src/mm-sms-receive-pecm30.c" \
    "$root/src/mm-speech-pecm30.c" \
    "$root/src/mm-speech-platform-pecm30.c" \
    "$root/src/pecm30-speech-lifecycle.c" \
    "$root/src/pecm30-speech-transport.c" \
    "$root/src/pecm30-speech-protocol.c" \
    "$root/src/pecm30-speech-parameter-pool.c" \
    "$root/src/pecm30-speech-prepare.c" \
    "$root/src/pecm30-speech-info.c" \
    "$root/src/pecm30-speech-pcm.c" \
    "$root/src/pecm30-speech-route.c" \
    "$root/src/pecm30-speech-backend.c" \
    "$root/src/pecm30-speech-platform.c" \
    "$root/src/pecm30-speech-media-latch.c" \
    "$root/src/pecm30-speech-reservation.c" \
    "$root/src/pecm30-speech-media-guard.c" \
    "$root/src/pecm30-speech-session.c" \
    "$root/src/pecm30-speech-bus.c" \
    "$root/src/mm-ims-pecm30.c" \
    "$root/src/mm-ims-bearer-pecm30.c" \
    "$root/src/mm-ims-dbus-pecm30.c" \
    "$root/src/mm-ims-transport-pecm30.c" \
    "$root/src/mm-apn-pecm30.c" \
    "$root/src/pecm30-apn-lease.c" \
    "$root/src/mm-ims-control-pecm30.c" \
    "$root/src/pecm30-ims-control-lease.c" \
    "$root/src/pecm30-ims-notify-lease.c" \
    "$root/src/mm-radio-pecm30.c" \
    "$root/src/pecm30-ereg-lease.c" \
    "$root/src/pecm30-identity.c"

"$compiler" -shared -fPIC $common_flags $include_flags "$@" \
    -o "$output/libmm-plugin-pecm30.so" "$link_flags"

"$compiler" $common_flags -I"$root/src" \
    "$root/src/pecm30-speech-bus-helper.c" \
    -o "$output/pecm30-speech-bus-helper"

echo "built $output/libmm-plugin-pecm30.so"
echo "built $output/pecm30-speech-bus-helper"
