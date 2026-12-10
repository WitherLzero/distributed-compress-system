#!/usr/bin/env bash
# 票 06 CP1：三方联调主链路烟测——真 master + 2 真 server + 真 client 宿主，
# mock 仅为 datanode 块存储目录（ADR-0001 边界：client 代码不知宿主真假）。
# 一键全链路：候选块自动 生块→浅压→深压 替换，读取解压与原始数据逐字节一致。
#
# 断言设计：
#   block_small（1MB 可压缩）终态 == CPS1+algorithm=1：§7.1 单魔数 CPS1 标识压缩格式、
#     algorithm 字节区分 LZ4(0)/LZMA(1)；深压资格只在浅压态上成立（DetectState 三态），
#     故 algorithm=1 即证明走过完整 生块→浅压→深压 链；字节一致由宿主 verify 阶段
#     经 ClientCore::Read 全量读回与原始副本比对（读取解压 == 原始数据，票 06 ①）。
#   block_tiny（4KB 随机不可压）终态仍生块：整块收益校验 kNoGain 放弃路径的 e2e 证据，
#     反复重试不崩（每轮扫描重估，§5.4）。
#   temp 目录无 *.tmp.* 残留：原子替换不留半成品（§3.1.4）。
# 用法: smoke_client_pipeline.sh [--build-dir DIR]；退出码 0=全断言通过；trap 兜底清场。
set -euo pipefail

BUILD_DIR=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$BUILD_DIR" ]]; then
  BUILD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/build"
fi
MASTER_BIN="$BUILD_DIR/src/master/compress_master"
SERVER_BIN="$BUILD_DIR/src/server/compress_server"
QUERY="$BUILD_DIR/tests/smoke_query"
HOST="$BUILD_DIR/tests/smoke_client_host"

for b in "$MASTER_BIN" "$SERVER_BIN" "$QUERY" "$HOST"; do
  [[ -x "$b" ]] || { echo "binary not found: $b" >&2; exit 2; }
done

# 老化阈值即测试本体：块创建后 2s 浅压候选、浅压替换后 4s 深压候选。
# run_sec 覆盖 浅压+深压+读回 全链，余量给慢机。
HB_INTERVAL=1; DEATH_TTL=3; DEATH_SCAN=1
SHALLOW_AGE=2; DEEP_AGE=4; RUN_SEC=18

WORK="$(mktemp -d /tmp/smoke-pipeline.XXXXXX)"
PIDFILE="$WORK/pids"
DATA="$WORK/data"; ORIG="$WORK/orig"; TEMP="$WORK/tmp"
MASTER_LOG="$WORK/master.log"; HOST_LOG="$WORK/host.log"
mkdir -p "$DATA" "$ORIG" "$TEMP"
touch "$PIDFILE"

cleanup() {
  if [[ "${KEEP_WORK:-0}" == "1" ]]; then
    echo "WORK kept: $WORK" >&2
    while read -r pid role; do
      [[ -z "${pid:-}" ]] && continue
      kill -9 "$pid" 2>/dev/null || true
    done < "$PIDFILE"
    return
  fi
  while read -r pid role; do
    [[ -z "${pid:-}" ]] && continue
    if kill -0 "$pid" 2>/dev/null; then
      kill -9 "$pid" 2>/dev/null || true
    fi
  done < "$PIDFILE"
  rm -rf "$WORK"
}
trap cleanup EXIT

pick_free_port() {
  local port
  while :; do
    port=$(( (RANDOM % 20000) + 30000 ))
    if ! ss -ltn | grep -q ":$port "; then
      echo "$port"; return
    fi
  done
}
MASTER_PORT="$(pick_free_port)"
MASTER_ADDR="127.0.0.1:$MASTER_PORT"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; tail -40 "$HOST_LOG" >&2 || true; exit 1; }

wait_count() {  # wait_count <期望数> <超时秒> <提示>（同 07：轮询不固定 sleep）
  local expect="$1" deadline="$2" hint="$3"
  local end=$((SECONDS + deadline))
  while (( SECONDS < end )); do
    if out="$("$QUERY" "$MASTER_ADDR" "$expect" 2>&1)"; then
      return 0
    fi
    sleep 0.2
  done
  echo "$out" >&2 || true
  fail "$hint (expect=$expect)"
}

# ================= 准备：mock 存储预置块集 =================
say "prepare: 1MB compressible + 4KB incompressible blocks"
head -c 1048576 /dev/zero | tr '\000' 'A' > "$DATA/block_small.bin"
head -c 4096 /dev/urandom > "$DATA/block_tiny.bin"
cp "$DATA/block_small.bin" "$ORIG/"; cp "$DATA/block_tiny.bin" "$ORIG/"

# ================= 起集群 =================
say "start master ($MASTER_ADDR)"
"$MASTER_BIN" --port "$MASTER_PORT" --heartbeat_interval_sec "$HB_INTERVAL" \
  --death_ttl_sec "$DEATH_TTL" --death_scan_interval_sec "$DEATH_SCAN" \
  >>"$MASTER_LOG" 2>&1 &
echo "$! master" >> "$PIDFILE"
wait_count 0 15 "master not ready"

say "start 2 servers"
for i in 1 2; do
  "$SERVER_BIN" --port 0 --master_addr "$MASTER_ADDR" >>"$WORK/server_$i.log" 2>&1 &
  echo "$! server#$i" >> "$PIDFILE"
done
wait_count 2 30 "servers did not all register"

# ================= 主链路：宿主全真跑（前台，run_sec 后自停并读回校验） =================
say "run client host (shallow=${SHALLOW_AGE}s deep=${DEEP_AGE}s run=${RUN_SEC}s)"
set +e
"$HOST" --data-dir "$DATA" --temp-dir "$TEMP" --master "$MASTER_ADDR" \
  --scan-sec 1 --sync-sec 1 --run-sec "$RUN_SEC" \
  --shallow-age "$SHALLOW_AGE" --deep-age "$DEEP_AGE" \
  --verify-dir "$ORIG" >"$HOST_LOG" 2>&1 &
HOST_PID=$!
# 轮询记录 magic 变迁（带时间戳）——既取 timeline 证据，也把「见过 CFS1」变成可断言
PREV=""; : > "$WORK/magic_trace"
while kill -0 "$HOST_PID" 2>/dev/null; do
  M="$(head -c4 "$DATA/block_small.bin" 2>/dev/null)"
  A="$(od -An -tu1 -j6 -N1 "$DATA/block_small.bin" 2>/dev/null | tr -d ' \n')"
  S="$M/alg$A"
  if [[ "$S" != "$PREV" ]]; then
    echo "t=${SECONDS}s state=$S" >> "$WORK/magic_trace"
    PREV="$S"
  fi
  sleep 0.3
done
wait "$HOST_PID"; HOST_RC=$?
set -e
cat "$WORK/magic_trace"

grep -q "HOST start" "$HOST_LOG" || fail "host did not start"
grep -q "HOST done" "$HOST_LOG" || fail "host did not finish run phase (rc=$HOST_RC)"
[[ "$HOST_RC" -eq 0 ]] || fail "host exit rc=$HOST_RC"
grep -q "VERIFY ok block_small" "$HOST_LOG" || fail "block_small readback mismatch"
grep -q "VERIFY ok block_tiny" "$HOST_LOG" || fail "block_tiny readback mismatch"
grep -q "HOST verify fails=0" "$HOST_LOG" || fail "verify has failures"
say "readback: all blocks byte-identical via ClientCore::Read"

# ================= 终态断言 =================
MAGIC_SMALL="$(head -c4 "$DATA/block_small.bin")"
ALG_SMALL="$(od -An -tu1 -j6 -N1 "$DATA/block_small.bin" | tr -d ' \n')"
[[ "$MAGIC_SMALL" == "CPS1" && "$ALG_SMALL" == "1" ]] || fail "block_small final='$MAGIC_SMALL/alg$ALG_SMALL' expect CPS1/alg=1 (生→浅→深 全链)"
say "block_small: CPS1 algorithm=1 LZMA (shallow+deep chain proven)"

MAGIC_TINY="$(head -c4 "$DATA/block_tiny.bin")"
[[ "$MAGIC_TINY" != "CPS1" ]] || fail "block_tiny unexpectedly compressed (magic='$MAGIC_TINY')"
say "block_tiny: still raw (kNoGain path held)"

if find "$TEMP" -name '*.tmp.*' | grep -q .; then
  fail "temp residue found: $(find "$TEMP" -name '*.tmp.*' | head -3)"
fi
say "temp dir clean"

say "PASS: client pipeline smoke"
