#!/usr/bin/env bash
#
# NexIOS 24 h burn-in driver (host side, x86_64 QEMU).
#
# Boots the built x86_64 ISO, starts the unbounded userspace burnin workload
# (userspace/burnin.c -> bin/burnin.c.elf), captures the whole serial stream
# into size-rotated chunk files and mirrors every warning-looking line into
# warnings.log. Nothing is truncated and nothing is lost when the ramdisk
# would have filled up: the guest writes no logs at all, the host does.
#
# Usage:
#   scripts/burnin.sh [hours] [builddir]
#     hours     run length in hours (default 24; 0 = run until Ctrl-C)
#     builddir  meson build directory (default build/meson-x86_64)
#
# Output (default under $BURNIN_DIR, else ./burnin-<timestamp>):
#   serial.in/.out   QEMU pipe endpoints
#   chunk-NNNN.log   rotated serial capture (default 64 MiB per chunk)
#   warnings.log     every ERROR / WARN / PANIC / CANARY MISMATCH line
#   qemu.log         QEMU's own stderr
#
# Environment:
#   BURNIN_DIR     output directory
#   BURNIN_CHUNK   chunk size in bytes (default 67108864 = 64 MiB)
#   BURNIN_APP     userspace app path (default /bin/burnin.c.elf)
#
set -u

hours="${1:-24}"
builddir="${2:-build/meson-x86_64}"

iso="$builddir/src/nexios-rtos.iso"
fat32="$builddir/packaging/fat32.img"
app="${BURNIN_APP:-/bin/burnin.c.elf}"
chunk_bytes="${BURNIN_CHUNK:-67108864}"

workdir="${BURNIN_DIR:-$PWD/burnin-$(date +%Y%m%d-%H%M%S)}"

die() {
    printf 'burnin: %s\n' "$*" >&2
    exit 1
}

[ -f "$iso" ] || die "missing ISO: $iso (build it first)"
[ -f "$fat32" ] || die "missing disk image: $fat32"

ovmf=""
for candidate in /opt/homebrew/share/qemu/edk2-x86_64-code.fd \
                 /usr/share/qemu/edk2-x86_64-code.fd \
                 /usr/local/share/qemu/edk2-x86_64-code.fd; do
    if [ -f "$candidate" ]; then
        ovmf="$candidate"
        break
    fi
done
if [ -z "$ovmf" ]; then
    for candidate in /opt/homebrew/Cellar/qemu/*/share/qemu/edk2-x86_64-code.fd; do
        if [ -f "$candidate" ]; then
            ovmf="$candidate"
            break
        fi
    done
fi
[ -n "$ovmf" ] || die "OVMF firmware not found"

mkdir -p "$workdir" || die "cannot create $workdir"
serial_in="$workdir/serial.in"
serial_out="$workdir/serial.out"
warnings="$workdir/warnings.log"
qemu_pid=""
rm -f "$serial_in" "$serial_out"
mkfifo "$serial_in" "$serial_out" || die "cannot create serial FIFOs"

cleanup() {
    if [ -n "$qemu_pid" ] && kill -0 "$qemu_pid" 2>/dev/null; then
        kill "$qemu_pid" 2>/dev/null
        wait "$qemu_pid" 2>/dev/null
    fi
    if [ -f "$warnings" ]; then
        printf 'burnin: done - %s warning lines in %s\n' \
            "$(wc -l < "$warnings" | tr -d ' ')" "$warnings"
    fi
}
trap cleanup EXIT INT TERM

# The FAT32 image is shared with any interactive QEMU: work on a scratch copy.
cp "$fat32" "$workdir/fat32.img" || die "cannot copy $fat32"

# Rotating capture: one reader, size-based chunks, warnings mirrored.  It is
# started first so QEMU's open of the FIFO write end never blocks.
(
    chunk_idx=1
    cur=$(printf '%s/chunk-%04d.log' "$workdir" "$chunk_idx")
    : > "$cur"
    size=0
    while IFS= read -r line; do
        printf '%s\n' "$line" >> "$cur"
        size=$((size + ${#line} + 1))
        case "$line" in
            *ERROR*|*WARN*|*PANIC*|*"CANARY MISMATCH"*)
                printf '%s\n' "$line" >> "$warnings" ;;
        esac
        if [ "$size" -ge "$chunk_bytes" ]; then
            chunk_idx=$((chunk_idx + 1))
            cur=$(printf '%s/chunk-%04d.log' "$workdir" "$chunk_idx")
            : > "$cur"
            size=0
        fi
    done < "$serial_out"
) &
reader_pid=$!

qemu-system-x86_64 \
    -cdrom "$iso" -m 256M \
    -serial "pipe:$workdir/serial" \
    -monitor none -display none \
    -netdev user,id=net0 \
    -device virtio-net-pci,netdev=net0,disable-legacy=on \
    -boot order=d \
    -drive "if=pflash,format=raw,readonly=on,file=$ovmf" \
    -cpu max \
    -drive "file=$workdir/fat32.img,format=raw,if=ide,index=1,media=disk" \
    -device virtio-rng-pci,disable-legacy=on \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -no-reboot > "$workdir/qemu.log" 2>&1 &
qemu_pid=$!

# Opening the write end unblocks once QEMU has the read end open.
exec 3>"$serial_in"

# Wait for the interactive shell banner, then start the workload.
ready=0
for _ in $(seq 1 300); do
    if grep -q "Type 'help'" "$workdir"/chunk-*.log 2>/dev/null; then
        ready=1
        break
    fi
    if ! kill -0 "$qemu_pid" 2>/dev/null; then
        die "QEMU exited before the shell prompt (see $workdir/qemu.log)"
    fi
    sleep 1
done
[ "$ready" = 1 ] || die "shell prompt never appeared"
printf 'loadelf %s\r' "$app" >&3
sleep 3
printf 'runelf\r' >&3
printf 'burnin: workload started in %s\n' "$workdir"

if [ "$hours" -gt 0 ] 2>/dev/null; then
    deadline=$((SECONDS + hours * 3600))
    while [ "$SECONDS" -lt "$deadline" ] && kill -0 "$qemu_pid" 2>/dev/null; do
        sleep 30
    done
else
    while kill -0 "$qemu_pid" 2>/dev/null; do
        sleep 30
    done
fi

exec 3>&-
kill "$qemu_pid" 2>/dev/null
wait "$qemu_pid" 2>/dev/null
qemu_pid=""
wait "$reader_pid" 2>/dev/null
