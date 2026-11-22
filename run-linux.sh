#!/usr/bin/env bash
# Runs every probe case on small loop-mounted Linux volumes. Needs root.
# Environment: PROBE (binary), OUT (results file), FSS (filesystems to try),
#              WORKROOT (where the volume images live; default /tmp).
set -u
here=$(cd "$(dirname "$0")" && pwd)
probe=${PROBE:-$here/build/probe}
out=${OUT:-$here/results/linux-$(hostname)-$(date +%Y%m%d-%H%M%S).jsonl}
fss=${FSS:-"ext4 ext4-1k xfs btrfs tmpfs f2fs vfat exfat"}
work=$(mktemp -d "${WORKROOT:-/tmp}/gyldan-space-probe.XXXXXX")
mnt=$work/mnt
img=$work/vol.img
mkdir -p "$mnt" "$(dirname "$out")"

size_of() { case $1 in xfs) echo 320M ;; btrfs) echo 256M ;; *) echo 64M ;; esac; }

have() {
    case $1 in
    tmpfs) return 0 ;;
    ext4-1k) command -v mkfs.ext4 >/dev/null ;;
    *) command -v "mkfs.$1" >/dev/null ;;
    esac
}

mkvol() {
    local fs=$1
    if [ "$fs" = tmpfs ]; then mount -t tmpfs -o size=64M tmpfs "$mnt"; return; fi
    rm -f "$img"
    truncate -s "$(size_of "$fs")" "$img"
    case $fs in
    ext4) mkfs.ext4 -q -F "$img" ;;
    ext4-1k) mkfs.ext4 -q -F -b 1024 "$img" ;;
    xfs) mkfs.xfs -q -f -m reflink=1 "$img" ;;
    btrfs) mkfs.btrfs -q -f "$img" >/dev/null ;;
    f2fs) mkfs.f2fs -q -f "$img" >/dev/null ;;
    vfat) mkfs.vfat "$img" >/dev/null ;;
    exfat) mkfs.exfat "$img" >/dev/null ;;
    esac || return 1
    mount -o loop "$img" "$mnt"
}

remount() { sync; umount "$mnt" && mount -o loop "$img" "$mnt"; }

rmvol() { sync; umount "$mnt" 2>/dev/null || umount -l "$mnt"; rm -f "$img"; }

note() { printf '{"event":"%s","label":"%s","reason":"%s"}\n' "$1" "$2" "$3" >>"$out"; }

run() {
    local label=$1
    shift
    timeout -s KILL 300 "$probe" "$@" --dir "$mnt" --label "$label" >>"$out" 2>>"$out.stderr"
    local rc=$?
    printf '{"event":"exit","label":"%s","args":"%s","status":%d}\n' "$label" "$*" "$rc" >>"$out"
}

for fs in $fss; do
    if ! have "$fs"; then note skipped "$fs" "no mkfs.$fs"; continue; fi
    while read -r name args; do
        [ -z "$name" ] && continue
        if mkvol "$fs"; then
            # shellcheck disable=SC2086
            run "$fs/$name" $args
            rmvol
        else
            note skipped "$fs/$name" "volume setup failed"
        fi
    done <<'EOF'
alloc-timing alloc-timing
fill-anon sparse-fill --variant anon-copy
fill-remap sparse-fill --variant private-remap
fill-none sparse-fill --variant none
fill-anon-continue sparse-fill --variant anon-copy --after-fault 16
fill-remap-continue sparse-fill --variant private-remap --after-fault 16
fill-anon-sleep sparse-fill --variant anon-copy --sleep 15
overwrite overwrite --variant anon-copy
overwrite-clone overwrite --variant anon-copy --clone 1
read-fault read-fault
swap-race swap-race
EOF
    # A durable checkpoint, then a transaction that runs out of space; then remount and verify.
    if mkvol "$fs"; then
        run "$fs/commit-fail" commit-fail --variant anon-copy
        if [ "$fs" = tmpfs ]; then
            run "$fs/verify-no-remount" verify  # tmpfs contents do not survive an unmount
        elif remount; then
            run "$fs/verify" verify
        else
            note skipped "$fs/verify" "remount failed"
        fi
        rmvol
    else
        note skipped "$fs/commit-fail" "volume setup failed"
    fi
done
rm -rf "$work"
echo "results: $out"
