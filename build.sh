#!/bin/sh
# Build daemond against the Astia sysroot provided by the libc package.
#
# ASTIA_ARCH selects the target (x86_64 default; aarch64, i686, mips,
# mips64, armv7, sparc, ppc64 are also supported).  Targets with the dynamic
# loader link daemonctl against libc.so like any user program.
set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
sysroot=${ASTIA_SYSROOT:-/tmp/astia-zsh-build/sysroot}
crt0=${ASTIA_CRT0:-$sysroot/lib/crt0.o}
clang=${CLANG:-clang}
arch=${ASTIA_ARCH:-x86_64}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}
out=${DAEMOND_BUILD:-$root/build}

# Supervisor-only flags.  daemonctl is always built -fPIE (possibly against
# shared libc), where a static TLS model such as local-exec is invalid, so
# anything TLS-model related must not leak out of the daemond compile/link.
supervisor_flags=

case "$arch" in
    x86_64)
        target=${ASTIA_TARGET:-x86_64-unknown-elf}
        arch_flags=${ASTIA_ARCH_CFLAGS:--mno-red-zone}
        image_base=${ASTIA_IMAGE_BASE:-0x40000000}
        base_flag="-Wl,-Ttext-segment=$image_base"
        # GNU ld accepts -Ttext-segment; lld does not, so only aarch64 forces it.
        static_link_flags=
        builtins_name=libclang_rt.builtins-x86_64.a
        ;;
    aarch64)
        target=${ASTIA_TARGET:-aarch64-unknown-elf}
        arch_flags=${ASTIA_ARCH_CFLAGS:--mno-outline-atomics}
        image_base=${ASTIA_IMAGE_BASE:-0x50000000}
        base_flag="-Wl,--image-base=$image_base"
        static_link_flags=-fuse-ld=lld
        builtins_name=libclang_rt.builtins-aarch64.a
        ;;
    i686)
        target=${ASTIA_TARGET:-i686-linux-gnu}
        arch_flags=${ASTIA_ARCH_CFLAGS:--mstackrealign}
        image_base=${ASTIA_IMAGE_BASE:-0x08048000}
        base_flag="-Wl,--image-base=$image_base"
        static_link_flags=-fuse-ld=lld
        builtins_name=libclang_rt.builtins-i386.a
        ;;
    ppc64)
        target=${ASTIA_TARGET:-powerpc64-unknown-linux-gnu}
        arch_flags=${ASTIA_ARCH_CFLAGS:--mcpu=power8 -mabi=elfv2 -mbig-endian}
        image_base=${ASTIA_IMAGE_BASE:-0x100000000}
        base_flag="-Wl,--image-base=$image_base"
        static_link_flags=-fuse-ld=lld
        builtins_name=libclang_rt.builtins-powerpc64.a
        ;;
    mips64)
        # N64 ABI.  ASTIA_BUILTINS must supply the soft-float helpers (see
        # astialibc tools/mips64-softfp-builtins.sh); the image base is the
        # kernel's mips64 user layout (0x00400000, below USEG).
        target=${ASTIA_TARGET:-mips64-linux-gnuabi64}
        arch_flags=${ASTIA_ARCH_CFLAGS:--march=mips64 -mabi=64 -mno-abicalls -mno-gpopt -msoft-float}
        supervisor_flags=-ftls-model=local-exec
        image_base=${ASTIA_IMAGE_BASE:-0x00400000}
        base_flag="-Wl,--image-base=$image_base -Wl,--gc-sections"
        static_link_flags=-fuse-ld=lld
        builtins_name=libclang_rt.builtins-mips64.a
        ;;
    *)
        echo "daemond: unknown ASTIA_ARCH '$arch'" >&2
        exit 1
        ;;
esac

resource_dir=$($clang --target="$target" -print-resource-dir)
builtins=${ASTIA_BUILTINS:-}
if [ -z "$builtins" ]; then
    builtins=$(find "$resource_dir" -name "$builtins_name" -print -quit 2>/dev/null || true)
fi
if [ -z "$builtins" ] && [ "$arch" = aarch64 ]; then
    builtins=$(aarch64-linux-gnu-gcc -print-libgcc-file-name)
fi
if [ -z "$builtins" ] && [ "$arch" = mips64 ]; then
    echo "daemond: ASTIA_BUILTINS is required for mips64 (soft-float helpers)" >&2
    exit 1
fi

includes="-isystem $resource_dir/include -isystem $sysroot/lib/include -isystem $sysroot/include"

mkdir -p "$out/obj" "$out/obj-daemonctl" "$out/bin"

for source in daemond.c units.c stop.c reply.c; do
    $clang --target="$target" -ffreestanding -fno-builtin -fno-pic -fno-pie \
        -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
        $supervisor_flags \
        -nostdinc $includes -I"$root" \
        -c "$root/$source" -o "$out/obj/${source%.c}.o"
done

$clang --target="$target" -ffreestanding -fno-builtin -fno-pic -fno-pie \
    -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
    $supervisor_flags \
    -nostdinc $includes $static_link_flags \
    -nostdlib -nostartfiles -nodefaultlibs -static -Wl,-no-pie -Wl,-e,_start \
    $base_flag -o "$out/bin/daemond" \
    "$crt0" "$out"/obj/*.o "$sysroot/lib/libastia_libc.a" "$builtins"

# Position-independent so the same object links into either the static or the
# dynamic PIE variant; a static non-PIE link of PIE objects stays valid.
$clang --target="$target" -ffreestanding -fno-builtin -fPIE \
    -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
    -nostdinc $includes -I"$root" \
    -c "$root/daemonctl.c" -o "$out/obj-daemonctl/daemonctl.o"

if [ "${ASTIA_STATIC_TOOLS:-0}" = 1 ]; then
    # One static binary, same startup as daemond.
    $clang --target="$target" -ffreestanding -fno-builtin -fno-pic -fno-pie \
        -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
        -nostdinc $includes $static_link_flags \
        -nostdlib -nostartfiles -nodefaultlibs -static -Wl,-no-pie -Wl,-e,_start \
        $base_flag -o "$out/bin/daemonctl" \
        "$crt0" "$out/obj-daemonctl/daemonctl.o" \
        "$sysroot/lib/libastia_libc.a" "$builtins"
else
    # daemonctl is a normal dynamic user program.  Keep its object out of the
    # supervisor's link line: both programs define main().
    $clang --target="$target" -ffreestanding -fno-builtin -fPIE \
        -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
        -nostdinc $includes \
        -fuse-ld=lld -nostdlib -Wl,-Bdynamic -Wl,-pie -Wl,-e,_start \
        -Wl,--allow-shlib-undefined \
        -Wl,--dynamic-linker=/lib/ld.astia.so -Wl,-rpath-link,"$sysroot/lib" \
        -o "$out/bin/daemonctl" "$crt0" "$out/obj-daemonctl/daemonctl.o" \
        "$sysroot/lib/libastiautils.so" "$sysroot/lib/libc.so" "$builtins"
fi

echo "built daemond: $out/bin/daemond"
echo "built daemonctl: $out/bin/daemonctl"
