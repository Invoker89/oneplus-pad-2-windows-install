#!/bin/bash
# Phase 0: current-state backup of OnePlus Pad 2 (caihong) boot-critical data.
# Run on the tablet as root (via SSH: password line + this script to `sudo -S bash -s`).
set -euo pipefail

OUT=/home/kali/pad2-backup-current
rm -rf "$OUT"
mkdir -p "$OUT/gpt" "$OUT/raw" "$OUT/meta"

echo "== date =="
date -u
uname -a

echo "== GPT raw + sgdisk backups =="
for d in /dev/sd?; do
  n=$(basename "$d")
  sz=$(blockdev --getsize64 "$d")
  echo "-- $n size=$sz"
  sgdisk --backup="$OUT/gpt/$n.gpt" "$d" || echo "sgdisk backup failed for $d"
  sgdisk --print "$d" > "$OUT/gpt/$n.sgdisk.txt" 2>&1 || true
  dd if="$d" of="$OUT/gpt/$n.head2M.bin" bs=1M count=2 status=none
  skip=$(( sz > 4194304 ? sz - 2097152 : 0 ))
  dd if="$d" of="$OUT/gpt/$n.tail2M.bin" bs=1M iflag=skip_bytes,count_bytes skip="$skip" count=2097152 status=none
done

echo "== metadata =="
lsblk -b -o NAME,MAJ:MIN,SIZE,RO,TYPE,FSTYPE,PARTLABEL,LABEL,UUID,PARTUUID,MOUNTPOINTS > "$OUT/meta/lsblk.txt" 2>&1 || true
cat /proc/partitions > "$OUT/meta/proc-partitions.txt"
cat /proc/cmdline > "$OUT/meta/cmdline.txt"
uname -a > "$OUT/meta/uname.txt"
cat /etc/os-release > "$OUT/meta/os-release.txt" 2>/dev/null || true
tar -C / -cf "$OUT/meta/proc-device-tree.tar" proc/device-tree 2>/dev/null || true
cp /boot/pad2-debug.log "$OUT/meta/" 2>/dev/null || true
dmesg > "$OUT/meta/dmesg.txt" 2>/dev/null || true

echo "== partition images =="
for p in boot_a boot_b dtbo_a dtbo_b init_boot_a init_boot_b esp; do
  dev="/dev/disk/by-partlabel/$p"
  if [ ! -e "$dev" ]; then
    echo "missing $p"
    continue
  fi
  echo "dumping $p ($(blockdev --getsize64 "$dev") bytes)"
  dd if="$dev" bs=4M status=none | gzip -1 > "$OUT/raw/$p.img.gz"
done

echo "== checksums =="
cd "$OUT"
find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS

chown -R kali:kali "$OUT"
du -sh "$OUT"
echo DONE
