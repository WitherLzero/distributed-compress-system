#!/usr/bin/env bash
# 票 06 CP2：三方联调异常三幕——杀 server 改投 / 杀 client 清扫 / master 重启恢复。
# 全部机器断言：轮询状态字节 + 退出码 + 读回字节一致，无人工目测。
#
# 幕一（验收②）：唯一 server 在深压 RPC 在途时被 kill -9 → client 超时/断连退避
#   改投新起的 server#2 → 任务完成、读回一致。在途证据 = kill 时刻 alg≠1（任务未完），
#   而 server#1 已死，完成只能经由 server#2 —— 改投得证（kTimeout/kConnRefused 同走
#   §5.3 退避重选路径，不区分 errno）。
#   数据用 25% 冗余 5MB（LZMA preset6 ≈2.3s 窗口 < 3s client 超时；收益 24% ≥ 10%）。
# 幕二（验收③）：深压在途 kill -9 宿主 → temp 残留（RPC 阶段通常无真实残留，
#   补一个种植残留钉死清扫断言）→ 重启宿主 Start() 清扫 → 任务重跑完成。
# 幕三（验收④）：kill -9 master → 宿主吃旧缓存继续完成压缩（无 master 可同步）
#   → 同端口复活 master → server 心跳重注册 → 注册表重建。
# 用法: smoke_client_chaos.sh [--build-dir DIR]；退出码 0=三幕全过；trap 兜底清场。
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
command -v python3 >/dev/null || { echo "python3 required for payload generation" >&2; exit 2; }

HB_INTERVAL=1; DEATH_TTL=3; DEATH_SCAN=1
SHALLOW_AGE=2; DEEP_AGE=4

WORK="$(mktemp -d /tmp/smoke-chaos.XXXXXX)"
PIDFILE="$WORK/pids"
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
    if ! ss -ltn | grep -q ":$port "; then echo "$port"; return; fi
  done
}
MASTER_PORT="$(pick_free_port)"
MASTER_ADDR="127.0.0.1:$MASTER_PORT"

say() { echo "== $*"; }
fail() { echo "FAIL: $*" >&2; for f in "$WORK"/*/host.log; do echo "--- $f" >&2; tail -20 "$f" >&2 2>/dev/null || true; done; exit 1; }

start_master() {
  "$MASTER_BIN" --port "$MASTER_PORT" --heartbeat_interval_sec "$HB_INTERVAL" \
    --death_ttl_sec "$DEATH_TTL" --death_scan_interval_sec "$DEATH_SCAN" \
    >>"$WORK/master.log" 2>&1 &
  echo "$! master" >> "$PIDFILE"
}
start_server() {  # start_server <tag>
  "$SERVER_BIN" --port 0 --master_addr "$MASTER_ADDR" >>"$WORK/server_$1.log" 2>&1 &
  echo "$! server#$1" >> "$PIDFILE"
}
# 慢深压块：2MB 全 A（LZ4/LZMA 都秒压、撑起收益）+ 3MB 随机（拖慢 LZMA 出窗口）。
# 收益两种算法均 ≈40%（≥10% 门）；LZMA preset6 ≈1.7s < 3s client 超时。
# （初版用 every-4th 字节置 A：LZMA 收益 24% 但 LZ4 最短匹配 4 字节吃不到 → 浅压无收益跳过，已废）
# 配方正式条目见票 06 CP2 台账 Challenge-1 裁决；换真实数据分布时 kill 时点断言须重算。
gen_slow_block() {  # gen_slow_block <path>
  local fast=$((2*1024*1024)) rand=$((3*1024*1024))
  { head -c "$fast" /dev/zero | tr '\000' 'A'; head -c "$rand" /dev/urandom; } > "$1"
}

wait_count() {  # wait_count <期望> <超时s> <提示>
  local expect="$1" deadline="$2" hint="$3" end=$((SECONDS + $2))
  while (( SECONDS < end )); do
    if out="$("$QUERY" "$MASTER_ADDR" "$expect" 2>&1)"; then return 0; fi
    sleep 0.2
  done
  echo "$out" >&2 || true; fail "$hint (expect=$expect)"
}
alg_of() { od -An -tu1 -j6 -N1 "$1" 2>/dev/null | tr -d ' \n'; }
wait_alg() {  # wait_alg <file> <期望alg> <超时s> <提示>
  local f="$1" want="$2" end=$((SECONDS + $3))
  while (( SECONDS < end )); do
    if [[ "$(alg_of "$f")" == "$want" ]]; then return 0; fi
    sleep 0.2
  done
  fail "$4 (alg=$(alg_of "$f") want=$want)"
}
wait_host() {  # wait_host <pid> <日志> —— 等宿主退出并断言 rc=0/VERIFY fails=0
  local pid="$1" log="$2" rc=0
  wait "$pid" || rc=$?
  [[ "$rc" -eq 0 ]] || fail "host rc=$rc (log=$log)"
  grep -q "HOST verify fails=0" "$log" || fail "host verify failed (log=$log)"
}
start_host() {  # start_host <actdir> <run_sec> —— 后台宿主，日志 <actdir>/host.log
  "$HOST" --data-dir "$1/data" --temp-dir "$1/tmp" --master "$MASTER_ADDR" \
    --scan-sec 1 --sync-sec 1 --run-sec "$2" \
    --shallow-age "$SHALLOW_AGE" --deep-age "$DEEP_AGE" \
    --verify-dir "$1/orig" >"$1/host.log" 2>&1 &
  echo "$! host" >> "$PIDFILE"
  HOST_PID=$!
}

# ================= 起集群（master + 仅 server#1） =================
say "setup: master + 1 server"
start_master
wait_count 0 15 "master not ready"
start_server 1
wait_count 1 30 "server#1 not registered"

# ================= 幕一：杀 server → 退避改投 =================
say "act1: kill server#1 mid-deep-RPC, failover to server#2"
A1="$WORK/act1"; mkdir -p "$A1/data" "$A1/orig" "$A1/tmp"
gen_slow_block "$A1/data/big1.bin"
cp "$A1/data/big1.bin" "$A1/orig/"
start_host "$A1" 25
wait_alg "$A1/data/big1.bin" 0 15 "act1: shallow not done"   # alg0 = 浅压完成（生块 alg 字节是数据非 0/1，先等魔数）
sleep "$(( DEEP_AGE ))"
sleep 0.8                                                       # 深压 RPC 在途窗口内
ALG_AT_KILL="$(alg_of "$A1/data/big1.bin")"
SRV1_PID="$(grep 'server#1' "$PIDFILE" | awk '{print $1}')"
kill -9 "$SRV1_PID"
[[ "$ALG_AT_KILL" != "1" ]] || fail "act1: deep finished before kill — 在途窗口未命中（应重跑）"
say "act1: server#1 killed at alg=$ALG_AT_KILL (task in flight)"
start_server 2
wait_alg "$A1/data/big1.bin" 1 40 "act1: deep not completed via server#2"
wait_host "$HOST_PID" "$A1/host.log"
grep -q "VERIFY ok big1.bin" "$A1/host.log" || fail "act1: readback mismatch"
say "act1: PASS — failover completed, bytes identical"

# ================= 幕二：杀 client → 重启清扫 =================
say "act2: kill -9 host mid-deep, restart sweeps temp"
A2="$WORK/act2"; mkdir -p "$A2/data" "$A2/orig" "$A2/tmp"
gen_slow_block "$A2/data/big2.bin"
cp "$A2/data/big2.bin" "$A2/orig/"
start_host "$A2" 60
wait_alg "$A2/data/big2.bin" 0 15 "act2: shallow not done"
sleep "$(( DEEP_AGE ))"
sleep 0.8
kill -9 "$HOST_PID"
sleep 0.3
REAL_RESIDUE="$(find "$A2/tmp" -name '*.tmp.*' | wc -l)"
# RPC 在途期被杀通常无真实 temp 残留（temp 在 RPC 返回后才创建）——种植一个
# 同形态残留钉死清扫断言；真实残留若存在则一并被清扫
echo planted > "$A2/tmp/big2.bin.tmp.planted"
say "act2: host killed (real residue=$REAL_RESIDUE, planted 1)"
start_host "$A2" 20
wait_host "$HOST_PID" "$A2/host.log"
grep -q "VERIFY ok big2.bin" "$A2/host.log" || fail "act2: readback mismatch"
[[ "$(alg_of "$A2/data/big2.bin")" == "1" ]] || fail "act2: not deep-compressed after restart"
if find "$A2/tmp" -name '*.tmp.*' | grep -q .; then
  fail "act2: temp residue survived restart sweep"
fi
say "act2: PASS — restart swept temp, task redone, bytes identical"

# ================= 幕三：杀 master → 旧缓存服役 → 复活重建 =================
say "act3: kill -9 master, stale cache serves, revive rebuilds registry"
A3="$WORK/act3"; mkdir -p "$A3/data" "$A3/orig" "$A3/tmp"
head -c 4194304 /dev/zero | tr '\000' 'A' > "$A3/data/big3.bin"
cp "$A3/data/big3.bin" "$A3/orig/"
start_server 3
wait_count 2 30 "act3: registry not back to 2"
start_host "$A3" 25
sleep 1.5                                                        # 宿主首轮同步落缓存
MASTER_PID="$(grep ' master' "$PIDFILE" | awk '{print $1}')"
kill -9 "$MASTER_PID"
if "$QUERY" "$MASTER_ADDR" 2 >/dev/null 2>&1; then
  fail "act3: query should fail while master dead"
fi
say "act3: master killed — compression must proceed on stale cache"
wait_alg "$A3/data/big3.bin" 1 30 "act3: deep not completed during master outage"
say "act3: deep completed with master dead (stale cache served)"
start_master
wait_count 2 30 "act3: registry not rebuilt after revive"
say "act3: master revived, servers re-registered"
wait_host "$HOST_PID" "$A3/host.log"
grep -q "VERIFY ok big3.bin" "$A3/host.log" || fail "act3: readback mismatch"
say "act3: PASS — stale-cache service + registry rebuild"

say "PASS: client chaos smoke (3 acts)"
