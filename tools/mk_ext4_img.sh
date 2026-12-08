#!/bin/bash
# 用 debugfs 把目录内容写进一个 ext4 镜像（不需要 root/mount）。
# usage: mk_ext4_img.sh OUT.img SRC_DIR [SIZE_MB]
set -euo pipefail

OUT="$1"
SRC="$2"
SIZE_MB="${3:-1024}"

rm -f "$OUT"
truncate -s "${SIZE_MB}M" "$OUT"
mkfs.ext4 -q -F "$OUT"

cd "$SRC"
# 先建目录，再写文件
find . -mindepth 1 -type d | sed 's|^\./||' | sort | while read -r d; do
    debugfs -w -R "mkdir /$d" "$OUT" >/dev/null 2>&1 || true
done
find . -mindepth 1 -type f | sed 's|^\./||' | sort | while read -r f; do
    d=$(dirname "$f")
    [ "$d" = "." ] || debugfs -w -R "mkdir /$d" "$OUT" >/dev/null 2>&1 || true
    debugfs -w -R "write $f /$f" "$OUT" >/dev/null 2>&1 || \
        echo "warning: debugfs write failed: $f" >&2
done
# 保持可执行位
find . -type f \( -name '*.sh' -o -perm -u+x \) | sed 's|^\./||' | while read -r f; do
    debugfs -w -R "sif /$f mode 0100755" "$OUT" >/dev/null 2>&1 || true
done

echo "$OUT"
