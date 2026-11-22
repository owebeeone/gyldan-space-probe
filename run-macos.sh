#!/usr/bin/env bash
# Runs every probe case on small disk-image volumes on macOS. No root needed.
# Environment: PROBE (binary), OUT (results file).
set -u
here=$(cd "$(dirname "$0")" && pwd)
probe=${PROBE:-$here/build/probe}
out=${OUT:-$here/results/macos-$(hostname -s)-$(date +%Y%m%d-%H%M%S).jsonl}
fss=("APFS" "HFS+" "ExFAT" "MS-DOS FAT32")
work=$(mktemp -d /tmp/gyldan-space-probe.XXXXXX)
mnt=$work/mnt
dmg=$work/vol.dmg
mkdir -p "$mnt" "$(dirname "$out")"

mkvol() {
    rm -f "$dmg"
    hdiutil create -quiet -size 64m -fs "$1" -volname probe "$dmg" || return 1
    hdiutil attach -quiet -nobrowse -noverify -mountpoint "$mnt" "$dmg"
}

remount() { sync; hdiutil detach -quiet -force "$mnt" && hdiutil attach -quiet -nobrowse -noverify -mountpoint "$mnt" "$dmg"; }

rmvol() { sync; hdiutil detach -quiet -force "$mnt"; rm -f "$dmg"; }

note() { printf '{"event":"%s","label":"%s","reason":"%s"}\n' "$1" "$2" "$3" >>"$out"; }

run() {
    local label=$1
    shift
    # perl alarm: macOS has no timeout(1)
    perl -e 'alarm shift; exec @ARGV' 300 "$probe" "$@" --dir "$mnt" --label "$label" >>"$out" 2>>"$out.stderr"
    local rc=$?
    printf '{"event":"exit","label":"%s","args":"%s","status":%d}\n' "$label" "$*" "$rc" >>"$out"
}

for fs in "${fss[@]}"; do
    tag=$(echo "$fs" | tr -cd 'A-Za-z0-9+')
    while read -r name args; do
        [ -z "$name" ] && continue
        if mkvol "$fs"; then
            # shellcheck disable=SC2086
            run "$tag/$name" $args
            rmvol
        else
            note skipped "$tag/$name" "volume setup failed"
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
        run "$tag/commit-fail" commit-fail --variant anon-copy
        if remount; then run "$tag/verify" verify; else note skipped "$tag/verify" "remount failed"; fi
        rmvol
    else
        note skipped "$tag/commit-fail" "volume setup failed"
    fi
done
rm -rf "$work"
echo "results: $out"
