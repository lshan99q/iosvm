# shellcheck shell=bash
# lib/common.sh —— 配置、颜色、通用工具、VM 定位、vphoned RPC 封装
[[ -n ${_IOSVM_COMMON_LOADED:-} ]] && return 0
_IOSVM_COMMON_LOADED=1

# ---------------------------------------------------------------- 配置 ----
# 默认值 → ~/.config/iosvm/config.env → 环境变量（环境变量优先级最高）
IOSVM_CONFIG=${IOSVM_CONFIG:-$HOME/.config/iosvm/config.env}
mkdir -p "$(dirname "$IOSVM_CONFIG")" 2>/dev/null || true
if [[ ! -f $IOSVM_CONFIG ]]; then
  cat > "$IOSVM_CONFIG" <<'CFG'
# iosvm-ctl 配置（可被同名环境变量覆盖）
#IOSVM_HOME=/data3/ios27
#IOSVM_SRC=/data3/ios27/vphone-linux
#IOSVM_DNS=223.5.5.5
#IOSVM_PROXY=
#IOSVM_DEFAULT_ACCEL=tcg
#IOSVM_VSOCK_SOCK=/tmp/vphone.sock
#IOSVM_CACHE_MAX_GB=20
CFG
fi
# shellcheck disable=SC1090
set -a; source "$IOSVM_CONFIG"; set +a

IOSVM_HOME=${IOSVM_HOME:-/data3/ios27}
SRC=${IOSVM_SRC:-$IOSVM_HOME/vphone-linux}
CACHE=${VSETUP_CACHE:-${IOSVM_CACHE:-$IOSVM_HOME/cache}}
VMS=${VSETUP_DEVICES:-$IOSVM_HOME/vms}
RELEASE=${VSETUP_RELEASE:-$HOME/vphone-setup-work/vphone-release}
LOGS=${IOSVM_LOGS:-$IOSVM_HOME/logs}
TMP=${IOSVM_TMP:-$IOSVM_HOME/tmp}
CATALOG=${IOSVM_CATALOG:-$CACHE/catalog}
JBCACHE=$CACHE/jb
LEGACY_DEVICES=${IOSVM_LEGACY_DEVICES:-/data/vphone-devices}
ASSUME_YES=${IOSVM_ASSUME_YES:-0}
IOSVM_DNS=${IOSVM_DNS:-223.5.5.5}
IOSVM_PROXY=${IOSVM_PROXY:-}
DEFAULT_ACCEL=${IOSVM_DEFAULT_ACCEL:-tcg}
VSOCK_SOCK=${IOSVM_VSOCK_SOCK:-/tmp/vphone.sock}
CACHE_MAX_GB=${IOSVM_CACHE_MAX_GB:-20}

LIB=${LIB:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}
JSONQ=$SRC/setup/lib/json_query.py
GETFW=$SRC/setup/lib/get-firmware.py
REPO_GH_URL=${IOSVM_GH_URL:-https://github.com/lshan99q/IOSVM.git}
QEMU_BIN=${IOSVM_QEMU:-$SRC/qemu/build/qemu-system-aarch64}
[[ -x $QEMU_BIN ]] || QEMU_BIN=$(command -v qemu-system-aarch64 || true)

find_vphone_cli() {
  local arch; arch=$(uname -m)
  local p=$SRC/linux-create/.build/out/out/Products/Release-linux-$arch/vphone-cli
  [[ -x $p ]] && { printf '%s\n' "$p"; return 0; }
  p=$SRC/linux-create/.build/out/out/Products/Debug-linux-$arch/vphone-cli
  [[ -x $p ]] && { printf '%s\n' "$p"; return 0; }
  return 1
}
VC=${VC:-$(find_vphone_cli || true)}

C_B=$'\033[1;34m'; C_Y=$'\033[1;33m'; C_R=$'\033[1;31m'; C_D=$'\033[2m'; C_0=$'\033[0m'
say()  { printf '%s==>%s %s\n' "$C_B" "$C_0" "$*"; }
info() { printf '    %s\n' "$*"; }
warn() { printf '%sWARN%s %s\n' "$C_Y" "$C_0" "$*" >&2; }
die()  { printf '%sERROR%s %s\n' "$C_R" "$C_0" "$*" >&2; _IOSVM_DYING=1; trap - ERR; exit "${2:-1}"; }
dim()  { printf '%s%s%s\n' "$C_D" "$*" "$C_0"; }
tty_ok() { [[ -t 0 && -t 1 ]]; }
have() { command -v "$1" >/dev/null 2>&1; }
is_there() { [[ -e $1 ]]; }

on_err() { local rc=$?; if [[ -z ${_IOSVM_DYING:-} && $rc != 2 && $rc != 3 ]]; then warn "第 $1 行失败（退出码 $rc）；日志：$LOGS/"; fi; exit "$rc"; }
trap 'on_err $LINENO' ERR

ensure_dirs() { mkdir -p "$CACHE" "$CATALOG" "$LOGS" "$TMP" "$VMS" "$JBCACHE"; }

free_gb() { df -BG --output=avail "$1" 2>/dev/null | tail -1 | tr -dc '0-9'; }

need_gb() { # 目录 需要GB 说明
  local gb; gb=$(free_gb "$1"); [[ -z $gb ]] && return 0
  if (( gb < $2 )); then die "磁盘空间不足：$1 只剩 ${gb}G，需要约 $2G（$3）" 3; fi
}

ask_yes() { # 提示 -> 0/1
  local prompt=$1
  [[ $ASSUME_YES == 1 ]] && return 0
  if ! tty_ok; then return 1; fi
  local a; read -r -p "$prompt [y/N] " a; [[ $a == y || $a == Y ]]
}

json_escape() { python3 -c 'import json,sys; print(json.dumps(sys.stdin.read())[1:-1])'; }
json_get() { # JSON 表达式
  python3 -c 'import json,sys
try:
    d=json.load(sys.stdin)
except Exception:
    sys.exit(1)
print(eval(sys.argv[1], {"d": d, "r": d.get("result") if isinstance(d,dict) else None}))' "$1"
}

# ---------------------------------------------------------------- VM 定位 --
vm_dir() { # name -> VM 路径
  local name=$1
  [[ -d $VMS/$name ]] && { printf '%s\n' "$VMS/$name"; return 0; }
  [[ -d $LEGACY_DEVICES/$name ]] && { printf '%s\n' "$LEGACY_DEVICES/$name"; return 0; }
  return 1
}

need_vm() { local d; d=$(vm_dir "$1") || die "VM 不存在：$1（VMS=$VMS，LEGACY=$LEGACY_DEVICES）" 2; printf '%s\n' "$d"; }

vm_running() { # path -> pid 或空
  local d=$1 p
  for p in $(pgrep -x qemu-system-aar 2>/dev/null || true); do
    tr '\0' '\n' < "/proc/$p/cmdline" 2>/dev/null | grep -q "file=$d/Disk.img" && { printf '%s\n' "$p"; return 0; }
  done
  return 1
}

guest_cid() { local d=$1; if [[ -f $d/cid ]]; then tr -dc '0-9' < "$d/cid"; else printf '3\n'; fi; }

cid_in_use() { # cid -> 0 被占
  local cid=$1 p
  [[ -f $VMS/*/cid ]] 2>/dev/null && grep -qsw "$cid" "$VMS"/*/cid 2>/dev/null && return 0
  for p in $(pgrep -x qemu-system-aar 2>/dev/null || true); do
    tr '\0' '\n' < "/proc/$p/cmdline" 2>/dev/null | grep -q "guest-cid=$cid" && return 0
  done
  return 1
}

free_cid() { local c=3; while cid_in_use "$c"; do c=$((c+1)); done; printf '%s\n' "$c"; }

# ---------------------------------------------------------------- 客机 RPC --
GUEST_PY=$LIB/guest.py

guest_rpc() { # vm_dir method [json]
  python3 "$GUEST_PY" --vm "$1" rpc "$2" "${3:-{\}}"
}

# 内部：把目录传给 guest.py
vm_dir_of() { printf '%s\n' "$1"; }

guest_health() { python3 "$GUEST_PY" --vm "$1" health; }

guest_wait_health() { python3 "$GUEST_PY" --vm "$1" wait-health --timeout "${2:-120}"; }

guest_eval() { # vm_dir js [timeout]
  python3 "$GUEST_PY" --vm "$1" eval --source "$2" --timeout "${3:-30000}"
}

guest_upload() { python3 "$GUEST_PY" --vm "$1" put "$2" "$3"; }

guest_launch() { # vm_dir bundle_id
  python3 "$GUEST_PY" rpc --vm "$1" apps.launch "$(printf '{"bundle_id":"%s"}' "$2")"
}

require_running() { # vm_dir
  local d=$1 pid
  pid=$(vm_running "$d") || die "VM 没在运行：$(basename "$d")（先 iosvm-ctl start）"
  guest_wait_health "$d" 60 >/dev/null || die "vphoned 未就绪：VM 可能没有 vphoned（检查 VM/config.plist 或串口日志）" 1
  printf '%s\n' "$pid"
}

need_stopped() { local d=$1; if vm_running "$d" >/dev/null; then die "VM 正在运行：$(basename "$d")；先 iosvm-ctl stop" 1; fi; }
