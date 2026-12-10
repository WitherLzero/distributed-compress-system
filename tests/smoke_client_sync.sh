# 票 02 CP3：client 列表同步端到端烟测——真 master + 2 server + 长驻 client 探针。
# 四幕：A 收敛 size=2 → B kill -9 server#2 收缩 size=1 → C kill master 沿用 kept=1
#       （故障窗口全程无 size=0）→ D 同端口复活 master，心跳重建后恢复 ok size=1。
# 与 07 脚本分工：smoke_query 断言 master 侧注册表（master truth），
#                 探针日志断言 client 侧缓存（client truth）——两侧各自独立取证。
# 用法: smoke_client_sync.sh [--build-dir DIR]；SMOKE_FAST=1 快进（ctest 与日常迭代）；
#       默认标准参数（验收口径）。退出码 0=全断言通过；trap 兜底清场，重复执行无残留。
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
PROBE="$BUILD_DIR/tests/smoke_client_probe"

for b in "$MASTER_BIN" "$SERVER_BIN" "$QUERY" "$PROBE"; do
  [[ -x "$b" ]] || { echo "binary not found: $b" >&2; exit 2; }
done

# ---- 参数：SMOKE_FAST=1 快进（判死几秒可见）；默认标准（验收） ----
if [[ "${SMOKE_FAST:-0}" == "1" ]]; then
  HB_INTERVAL=1; DEATH_TTL=2; DEATH_SCAN=1; SYNC_MS=500
else
  HB_INTERVAL=5; DEATH_TTL=20; DEATH_SCAN=1; SYNC_MS=1000
fi

WORK="$(mktemp -d /tmp/smoke-client.XXXXXX)"
PIDFILE="$WORK/pids"          # 每行 "<pid> <role>"——$! 直取，禁止 pgrep -f（07 教训）
MASTER_LOG="$WORK/master.log"
PROBE_LOG="$WORK/probe.log"
touch "$PIDFILE" "$PROBE_LOG"

cleanup() {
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
fail() { echo "FAIL: $*" >&2; exit 1; }

# master 侧轮询（同 07：不固定 sleep——慢机上固定 sleep 必 flaky）
wait_count() {  # wait_count <期望数> <超时秒> <提示>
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

# client 侧轮询：只查 mark 之后的新行——早期幕的同形行（如 size=1）不造成假阳性
PROBE_MARK=0
mark_probe() { PROBE_MARK=$(wc -l < "$PROBE_LOG"); }
wait_log() {  # wait_log <pattern> <超时秒> <提示>
  local pat="$1" deadline="$2" hint="$3"
  local end=$((SECONDS + deadline))
  while (( SECONDS < end )); do
    if tail -n +$((PROBE_MARK + 1)) "$PROBE_LOG" | grep -q "$pat"; then
      return 0
    fi
    sleep 0.2
  done
  tail -30 "$PROBE_LOG" >&2 || true
  fail "$hint (pattern='$pat' after line $PROBE_MARK)"
}

# ================= 幕 A：收敛 =================
say "A: start master ($MASTER_ADDR, hb=${HB_INTERVAL}s ttl=${DEATH_TTL}s scan=${DEATH_SCAN}s)"
"$MASTER_BIN" --port "$MASTER_PORT" --heartbeat_interval_sec "$HB_INTERVAL" \
  --death_ttl_sec "$DEATH_TTL" --death_scan_interval_sec "$DEATH_SCAN" \
  >>"$MASTER_LOG" 2>&1 &
echo "$! master" >> "$PIDFILE"
wait_count 0 15 "master not ready"

say "A: start 2 servers"
for i in 1 2; do
  "$SERVER_BIN" --port 0 --master_addr "$MASTER_ADDR" >>"$WORK/server_$i.log" 2>&1 &
  echo "$! server#$i" >> "$PIDFILE"
done
wait_count 2 30 "servers did not all register"

say "A: start client probe (interval=${SYNC_MS}ms)"
"$PROBE" "$MASTER_ADDR" "$SYNC_MS" >"$PROBE_LOG" 2>&1 &
echo "$! probe" >> "$PIDFILE"
wait_log "SYNC ok size=2" 15 "act A: client cache did not converge to 2"
say "A: converged — cache size=2"

# ================= 幕 B：收缩 =================
say "B: kill -9 server#2 (scheduler reclaim 常态路径)"
TARGET=$(awk '$2=="server#2" {print $1}' "$PIDFILE")
[[ -n "$TARGET" ]] || fail "server#2 pid not in pidfile"
kill -9 "$TARGET"
mark_probe
BOUND=$((DEATH_TTL + 2 * DEATH_SCAN + 6))   # ttl + 扫描 + 同步拍余量
wait_log "SYNC ok size=1" "$BOUND" "act B: cache did not shrink to 1 after kill"
say "B: shrunk — cache size=1 within ${BOUND}s"

# ================= 幕 C：沿用 =================
say "C: kill -9 master (crash 是常态, 设计文档 §6.4)"
MASTER_PID=$(awk '$2=="master" {p=$1} END {print p}' "$PIDFILE")
kill -9 "$MASTER_PID"
mark_probe
wait_log "SYNC fail kept=1" 15 "act C: probe did not report sync failure after master kill"
sleep 2  # 再覆盖数拍，确认窗口内无空表采纳
if tail -n +$((PROBE_MARK + 1)) "$PROBE_LOG" | grep -qE 'size=0|kept=0'; then
  fail "act C: cache went empty during master outage (stale-keep violated)"
fi
say "C: stale-keep — kept=1 throughout outage, no empty adoption"

# ================= 幕 D：恢复 =================
# 同端口复活（真实部署 master 地址不变，client 持有的 addr 才能复用）。
# 注意：复活后、server 重心跳前的窗口内 master 合法返回空表（ADR-0002 无持久化），
# 探针出现 ok size=0 是设计瞬态而非回归——本幕只断言最终恢复 ok size=1。
say "D: revive master on same port $MASTER_PORT"
"$MASTER_BIN" --port "$MASTER_PORT" --heartbeat_interval_sec "$HB_INTERVAL" \
  --death_ttl_sec "$DEATH_TTL" --death_scan_interval_sec "$DEATH_SCAN" \
  >>"$MASTER_LOG" 2>&1 &
echo "$! master" >> "$PIDFILE"
wait_count 1 20 "act D: surviving server did not re-register after master restart"
mark_probe
wait_log "SYNC ok size=1" 15 "act D: client cache did not resume to 1 after master restart"
say "D: recovered — sync resumed, cache size=1"

# ================= 清场（优雅停机，trap 兜底 kill -9） =================
say "graceful stop: TERM probe + servers + master"
while read -r pid role; do
  kill -TERM "$pid" 2>/dev/null || true
done < "$PIDFILE"
while read -r pid role; do
  timeout 15 tail --pid="$pid" -f /dev/null 2>/dev/null || echo "WARN: $role pid=$pid slow to exit" >&2
done < "$PIDFILE"

say "PASS: converge=2 -> shrink=1 -> stale-keep -> recover=1"
