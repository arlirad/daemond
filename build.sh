#!/bin/sh
# Build daemond against the Astia sysroot provided by the libc package.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
sysroot=${ASTIA_SYSROOT:-/tmp/astia-zsh-build/sysroot}
crt0=${ASTIA_CRT0:-$sysroot/lib/crt0.o}
clang=${CLANG:-clang}
target=${ASTIA_TARGET:-x86_64-unknown-elf}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}
out=${DAEMOND_BUILD:-$root/build}

resource_dir=$($clang --target="$target" -print-resource-dir)
builtins=$resource_dir/lib/linux/libclang_rt.builtins-x86_64.a

mkdir -p "$out/obj" "$out/obj-daemonctl" "$out/bin"

for source in daemond.c units.c stop.c reply.c; do
    $clang --target="$target" -ffreestanding -fno-builtin -fno-pic -fno-pie \
        -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone \
        -nostdinc -isystem "$resource_dir/include" -isystem "$sysroot/lib/include" -isystem "$sysroot/include" \
        -I"$root" -c "$root/$source" -o "$out/obj/${source%.c}.o"
done

$clang --target="$target" -ffreestanding -fno-builtin -fno-pic -fno-pie \
    -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone \
    -nostdinc -isystem "$resource_dir/include" -isystem "$sysroot/lib/include" -isystem "$sysroot/include" \
    -nostdlib -nostartfiles -nodefaultlibs -static -Wl,-no-pie -Wl,-e,_start \
    -Wl,-Ttext-segment=0x40000000 -o "$out/bin/daemond" \
    "$crt0" "$out"/obj/*.o "$sysroot/lib/libastia_libc.a" "$builtins"

# daemonctl is a normal dynamic user program.  Keep its object out of the
# supervisor's link line: both programs define main().
$clang --target="$target" -ffreestanding -fno-builtin -fPIE \
    -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone \
    -nostdinc -isystem "$resource_dir/include" -isystem "$sysroot/lib/include" -isystem "$sysroot/include" \
    -I"$root" -c "$root/daemonctl.c" -o "$out/obj-daemonctl/daemonctl.o"

$clang --target="$target" -ffreestanding -fno-builtin -fPIE \
    -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone \
    -nostdinc -isystem "$resource_dir/include" -isystem "$sysroot/lib/include" -isystem "$sysroot/include" \
    -nostdlib -Wl,-Bdynamic -Wl,-pie -Wl,-e,_start \
    -Wl,--dynamic-linker=/lib/ld.astia.so -Wl,-rpath-link,"$sysroot/lib" \
    -o "$out/bin/daemonctl" "$crt0" "$out/obj-daemonctl/daemonctl.o" \
    "$sysroot/lib/libc.so" "$builtins"

echo "built daemond: $out/bin/daemond"
echo "built daemonctl: $out/bin/daemonctl"
