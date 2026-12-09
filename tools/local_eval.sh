#!/bin/bash
# 本地复现官方初赛评测（pre-2025 测例）。
#
#   tools/local_eval.sh                     # basic + busybox + lua, glibc, virtio-mmio
#   tools/local_eval.sh -g basic            # 只跑 basic
#   tools/local_eval.sh --pci               # 用 if=virtio（PCI）挂盘
#   tools/local_eval.sh -v musl             # musl 镜像
#   tools/local_eval.sh -v glibc -v musl    # 两种都跑
#   tools/local_eval.sh --timeout 600
#
# 依赖：qemu-system-riscv64、mkfs.ext4、debugfs、riscv64-linux-gnu-gcc。
# musl 需要 riscv64-linux-musl-gcc（MUSL_CC 可覆盖）。
# 官方测例源码：OSCOMP_SRC（默认 /tmp/oscomp-pre2025）。
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CHAPTER="$ROOT/06-Syscall"
KERNEL="$CHAPTER/out/kernel.elf"
SRC="${OSCOMP_SRC:-/tmp/oscomp-pre2025}"
BUILD="${LOCAL_EVAL_BUILD:-/tmp/xos-eval-build}"
RESULTS="$ROOT/tools/results"
EVAL_GROUPS="basic busybox lua"
VARIANTS="glibc"
BUS="mmio"
TIMEOUT="${EVAL_TIMEOUT:-300}"
DO_BUILD=1
TAG=""
MUSL_CC="${MUSL_CC:-/tmp/musl-cross/riscv64-linux-musl-cross/bin/riscv64-linux-musl-gcc}"
MUSL_SYSROOT="${MUSL_SYSROOT:-$(dirname "$(dirname "$MUSL_CC")")/riscv64-linux-musl}"

usage() { sed -n '2,17p' "$0"; }

while [ $# -gt 0 ]; do
    case "$1" in
        -g|--groups) EVAL_GROUPS="$2"; shift 2 ;;
        -v|--variant) VARIANTS="$2"; shift 2 ;;
        --pci) BUS="pci"; shift ;;
        --mmio) BUS="mmio"; shift ;;
        --timeout) TIMEOUT="$2"; shift 2 ;;
        --no-build) DO_BUILD=0; shift ;;
        --tag) TAG="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

mkdir -p "$RESULTS" "$BUILD"

need() { command -v "$1" >/dev/null 2>&1 || { echo "缺少工具: $1" >&2; exit 1; }; }
need qemu-system-riscv64
need mkfs.ext4
need debugfs
need riscv64-unknown-elf-gcc

# ---------- 编译内核 ----------
if [ "$DO_BUILD" = 1 ]; then
    echo "==> build kernel"
    make -C "$CHAPTER" >/tmp/xos-build.log 2>&1 || {
        echo "内核编译失败，见 /tmp/xos-build.log" >&2
        tail -20 /tmp/xos-build.log >&2
        exit 1
    }
fi
[ -f "$KERNEL" ] || { echo "kernel not found: $KERNEL" >&2; exit 1; }

# ---------- 构建测例（按 variant 缓存） ----------
build_basic() {
    local d="$SRC/basic/user/build/riscv64"
    if [ ! -x "$d/brk" ]; then
        echo "==> build basic"
        local cmake_bin
        cmake_bin="$(command -v cmake || true)"
        if [ -z "$cmake_bin" ] && [ -x /tmp/cmakepkg/root/usr/bin/cmake ]; then
            export CMAKE_ROOT=/tmp/cmakepkg/root/usr/share/cmake-3.22
            export LD_LIBRARY_PATH=/tmp/cmakepkg/root/usr/lib/x86_64-linux-gnu
            cmake_bin=/tmp/cmakepkg/root/usr/bin/cmake
        fi
        [ -n "$cmake_bin" ] || { echo "需要 cmake 来构建 basic" >&2; exit 1; }
        mkdir -p "$SRC/basic/user/build"
        ( cd "$SRC/basic/user/build" && \
          "$cmake_bin" -DARCH=riscv64 -DCHAPTER=7 .. >/dev/null && \
          make -j"$(nproc)" >/dev/null )
        cp "$SRC/basic/user/src/oscomp/run-all.sh" \
           "$SRC/basic/user/src/oscomp/text.txt" "$d/"
        mkdir -p "$d/mnt" && touch "$d/mnt/test_mount"
    fi
}

build_busybox() {
    local v="$1" out="$BUILD/bin/$1/busybox"
    [ -x "$out" ] && return
    echo "==> build busybox ($v)"
    mkdir -p "$BUILD/bin/$v"
    cp "$SRC/config/busybox-config-riscv64" "$SRC/busybox/.config"
    make -C "$SRC/busybox" clean >/dev/null 2>&1
    if [ "$v" = glibc ]; then
        make -C "$SRC/busybox" CC="riscv64-linux-gnu-gcc -static" \
             STRIP=riscv64-linux-gnu-strip -j"$(nproc)" >/dev/null 2>&1
    else
        [ -x "$MUSL_CC" ] || { echo "缺少 musl 交叉编译器: $MUSL_CC" >&2; exit 1; }
        make -C "$SRC/busybox" CC="$MUSL_CC -static -no-pie" \
             STRIP="${MUSL_CC%gcc}strip" -j"$(nproc)" >/dev/null 2>&1
    fi
    cp "$SRC/busybox/busybox" "$out"
}

build_libctest() {
    local v="$1" cc prefix ldf
    if [ "$v" = glibc ]; then
        cc="riscv64-linux-gnu-gcc"
        prefix="riscv64-linux-gnu-"
        ldf="-Os -s -lpthread -lm -lrt"
    else
        [ -x "$MUSL_CC" ] || { echo "缺少 musl 交叉编译器: $MUSL_CC" >&2; exit 1; }
        cc="$MUSL_CC"
        prefix="riscv64-linux-musl-"
        # musl gcc 默认 PIE，静态链接会报 read-only segment reloc
        ldf="-Os -s -lpthread -lm -lrt -no-pie"
    fi
    local ccdir stamp="$SRC/libc-test/.build-variant"
    ccdir="$(dirname "$cc")"
    [ "$ccdir" = "." ] && ccdir=""
    # 同一 variant 已构建过就直接复用（两种 variant 的目标文件不兼容）
    if [ -f "$SRC/libc-test/disk/entry-static.exe" ] &&
       [ "$(cat "$stamp" 2>/dev/null)" = "$v" ]; then
        return 0
    fi
    echo "==> build libc-test ($v)"
    make -C "$SRC/libc-test" clean >/dev/null 2>&1
    PATH="${ccdir:+$ccdir:}$PATH" make -C "$SRC/libc-test" \
         PREFIX="$prefix" LDFLAGS="$ldf" -j"$(nproc)" disk >/dev/null 2>&1 || {
        echo "libc-test 构建失败" >&2; return 1
    }
    echo "$v" > "$stamp"
}

build_lua() {
    local v="$1" out="$BUILD/bin/$1/lua"
    [ -x "$out" ] && return
    echo "==> build lua ($v)"
    mkdir -p "$BUILD/bin/$v"
    make -C "$SRC/lua" clean >/dev/null 2>&1
    if [ "$v" = glibc ]; then
        make -C "$SRC/lua" CC="riscv64-linux-gnu-gcc -static" \
             -j"$(nproc)" >/dev/null 2>&1
    else
        [ -x "$MUSL_CC" ] || { echo "缺少 musl 交叉编译器: $MUSL_CC" >&2; exit 1; }
        make -C "$SRC/lua" CC="$MUSL_CC -static -no-pie" \
             -j"$(nproc)" >/dev/null 2>&1
    fi
    cp "$SRC/lua/src/lua" "$out"
}

assemble() {
    local v="$1"
    local ROOTDIR="$BUILD/root-$v"
    rm -rf "$ROOTDIR"
    mkdir -p "$ROOTDIR"

    for g in $EVAL_GROUPS; do
        case "$g" in
            basic)
                build_basic
                mkdir -p "$ROOTDIR/basic"
                cp -r "$SRC/basic/user/build/riscv64/." "$ROOTDIR/basic/"
                cp "$SRC/scripts/basic/basic_testcode.sh" "$ROOTDIR/"
                ;;
            busybox)
                build_busybox "$v"
                cp "$BUILD/bin/$v/busybox" "$ROOTDIR/"
                cp "$SRC/scripts/busybox/"* "$ROOTDIR/"
                ;;
            lua)
                build_lua "$v"
                cp "$BUILD/bin/$v/lua" "$ROOTDIR/"
                cp "$SRC/scripts/lua/"* "$ROOTDIR/"
                ;;
            libctest)
                build_libctest "$v" || exit 1
                cp -r "$SRC/libc-test/disk/." "$ROOTDIR/"
                mkdir -p "$ROOTDIR/lib"
                # dlopen 测例按 argv[0] 的相对路径找 .so，根目录和 lib 都放一份
                cp "$SRC/libc-test/src/functional/"*.so "$ROOTDIR/lib/" 2>/dev/null || true
                cp "$SRC/libc-test/src/regression/"*.so "$ROOTDIR/lib/" 2>/dev/null || true
                cp "$SRC/libc-test/src/functional/"*.so "$ROOTDIR/" 2>/dev/null || true
                cp "$SRC/scripts/libctest/"* "$ROOTDIR/"
                ;;
            *) echo "未知组: $g" >&2; exit 2 ;;
        esac
    done

    mkdir -p "$ROOTDIR/lib"
    # basic 是 riscv64-linux-gnu-gcc 编出来的动态 ELF，两种镜像都要 glibc loader
    cp /usr/riscv64-linux-gnu/lib/ld-linux-riscv64-lp64d.so.1 \
       /usr/riscv64-linux-gnu/lib/libc.so.6 \
       /usr/riscv64-linux-gnu/lib/libm.so.6 "$ROOTDIR/lib/" 2>/dev/null || true
    if [ "$v" = musl ] && [ -f "$MUSL_SYSROOT/lib/libc.so" ]; then
        # musl.cc 包里的 ld-musl-riscv64.so.1 是指向宿主机 /lib/libc.so 的断链，
        # 必须用同目录的 libc.so 复制成两个名字
        cp "$MUSL_SYSROOT/lib/libc.so" "$ROOTDIR/lib/ld-musl-riscv64.so.1"
        cp "$MUSL_SYSROOT/lib/libc.so" "$ROOTDIR/lib/libc.so"
    fi

    sed -E -i \
      "s/#### OS COMP TEST GROUP ([^ ]+) ([^ ]+) ####/#### OS COMP TEST GROUP \1 \2-$v ####/g" \
      "$ROOTDIR"/*_testcode.sh 2>/dev/null || true

    bash "$ROOT/tools/mk_ext4_img.sh" "$BUILD/eval-$v-$BUS.img" "$ROOTDIR" 1024 >/dev/null
}

run_one_variant() {
    local v="$1"
    local IMG="$BUILD/eval-$v-$BUS.img"
    local TS LOG
    TS="$(date +%Y%m%d-%H%M%S)"
    [ -n "$TAG" ] && TS="$TS-$TAG"
    LOG="$RESULTS/eval-$v-$BUS-$TS.log"

    local QEMU_ARGS=(-machine virt -kernel "$KERNEL" -m 1G -nographic -smp 1
                     -bios default -no-reboot)
    if [ "$BUS" = pci ]; then
        QEMU_ARGS+=(-drive "file=$IMG,if=virtio,format=raw")
    else
        QEMU_ARGS+=(-drive "file=$IMG,if=none,format=raw,id=x0"
                    -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0)
    fi

    echo "==> run qemu ($v/$BUS), log: $LOG"
    local START END RC
    START=$(date +%s)
    timeout --signal=KILL "$TIMEOUT" qemu-system-riscv64 "${QEMU_ARGS[@]}" >"$LOG" 2>&1
    RC=$?
    END=$(date +%s)

    echo
    echo "===== summary ($v/$BUS, $((END-START))s, qemu_rc=$RC) ====="
    grep -a 'OS COMP TEST GROUP' "$LOG" || echo "(no group markers)"
    echo "basic  : $(grep -ac '========== END test_' "$LOG") passed markers," \
         "$(grep -ac 'Assert Fatal' "$LOG") assert-fatal"
    echo "busybox: $(grep -ac 'testcase busybox .* success' "$LOG") success," \
         "$(grep -ac 'testcase busybox .* fail' "$LOG") fail"
    echo "lua    : $(grep -ac 'testcase lua .* success' "$LOG") success," \
         "$(grep -ac 'testcase lua .* fail' "$LOG") fail"
    echo "异常   : $(grep -ac 'Exception:' "$LOG") 条," \
         "unknown syscall $(grep -ac 'unknown syscall' "$LOG") 条"
    echo "日志   : $LOG"
}

for v in $VARIANTS; do
    assemble "$v"
    run_one_variant "$v"
done
