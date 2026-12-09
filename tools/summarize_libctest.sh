#!/bin/bash
# 汇总 QEMU 日志里的 libc-test 结果（runtest.exe 的 PASS/FAIL 行）。
# usage: summarize_libctest.sh LOG
set -uo pipefail
LOG="${1:?usage: $0 LOG}"

# 串口输出行尾是 \r\n，不要用 '^Pass!$'
pass=$(grep -ac '^Pass!' "$LOG")
fail=$(grep -ac '^FAIL ' "$LOG")

echo "libctest: pass=$pass fail=$fail"
echo
echo "--- FAIL 明细 ---"
grep -a '^FAIL ' "$LOG" | sed 's/^FAIL //' | sort || true
echo
echo "--- 超时/内部错误 ---"
grep -a 'timed out\|internal\|sig(sigtimedwait\|waitpid failed' "$LOG" | head -20 || true
