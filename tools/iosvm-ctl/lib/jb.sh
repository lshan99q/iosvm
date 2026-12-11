# shellcheck shell=bash
# lib/jb.sh —— Phase 1.5 越狱引导：vphoned bootstrap（Lakr233/Irisin）→ Irisin App 装 Sileo
IRISIN_REPO=${IRISIN_REPO:-Lakr233/Irisin}
JB_LAYOUT_DEFAULT=${JB_LAYOUT:-rootless}

_guest_stat() { # vm path -> "ok" | ""
  guest_eval "$1" "try { var s = fs.stat(\"$2\"); print(\"ok\"); } catch (e) { print(\"missing\"); }" 15000 \
    | python3 -c 'import json,sys
d=json.load(sys.stdin); r=d.get("result",{}); print("ok" if "ok" in (r.get("output") or "") else "")'
}

_jb_roots() { # vm -> 多行 root 路径
  guest_rpc "$1" bootstrap.inspect | python3 -c 'import json,sys
d=json.load(sys.stdin).get("result") or {}
for r in d.get("roots") or []: print(r)'
}

fetch_irisin_deb() { # -> 本地 deb 路径（缓存）；失败返回 1
  mkdir -p "$JBCACHE"
  local latest=$JBCACHE/.latest.json
  if curl -fsSL --retry 3 --connect-timeout 10 "https://api.github.com/repos/$IRISIN_REPO/releases/latest" -o "$latest"; then
    local url name expect
    url=$(python3 - "$latest" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
for a in d.get("assets") or []:
    n=a.get("name","")
    if n.endswith(".deb") and ("arm64" in n or "iphoneos" in n):
        print(a.get("browser_download_url","")); break
PY
)
    expect=$(python3 - "$latest" <<'PY'
import json,sys
d=json.load(open(sys.argv[1]))
for a in d.get("assets") or []:
    n=a.get("name","")
    if n.endswith(".deb") and ("arm64" in n or "iphoneos" in n):
        print(a.get("digest","") or ""); break
PY
)
    name=$(basename "${url:-x}")
    [[ -n $url ]] || { warn "GitHub 上没有 arm64 deb 资源"; return 1; }
    local dest=$JBCACHE/$name
    if [[ -s $dest ]]; then info "已有缓存：$dest"; printf '%s\n' "$dest"; return 0; fi
    say "下载 Irisin：$name"
    curl -fL --retry 3 -C - --connect-timeout 15 -o "$dest.part" "$url" || { warn "下载失败"; return 1; }
    mv "$dest.part" "$dest"
    if [[ $expect == sha256:* ]]; then
      local got; got=$(sha256sum "$dest" | cut -d' ' -f1)
      [[ $got == "${expect#sha256:}" ]] && info "SHA-256 校验通过" || { warn "SHA-256 不匹配"; rm -f "$dest"; return 1; }
    fi
    printf '%s\n' "$dest"
    return 0
  fi
  warn "连不上 GitHub API；将让客机自行下载"
  return 1
}

_jb_wait_status() { # vm timeout
  local d=$1 deadline=$(( $(date +%s) + ${2:-600} )) last=''
  while (( $(date +%s) < deadline )); do
    local st; st=$(guest_rpc "$d" bootstrap.status 2>/dev/null || true)
    local phase; phase=$(printf '%s' "$st" | json_get 'r.get("phase","")' 2>/dev/null || true)
    if [[ -n $phase && $phase != "$last" ]]; then info "bootstrap：$phase"; last=$phase; fi
    case $phase in
      done|completed|installed|ready|finished) return 0 ;;
      failed|error) warn "bootstrap 失败：$st"; return 1 ;;
    esac
    sleep 3
  done
  warn "bootstrap 超时（${2:-600}s），最后状态：$last"
  return 1
}

_jb_ui_bootstrap() { # vm -> 0 已在主屏看到 Sileo，1 未完成
  local d=$1 i
  for i in $(seq 1 40); do
    local tree; tree=$(guest_rpc "$d" ui.tree 2>/dev/null || true)
    [[ -z $tree ]] && { sleep 2; continue; }
    local tap; tap=$(printf '%s' "$tree" | python3 - <<'PY'
import json,sys,re
try: d=json.load(sys.stdin)
except Exception: sys.exit(0)
cand=[]
def walk(n):
    if not isinstance(n,dict): return
    t=(n.get("text") or n.get("label") or n.get("value") or "")
    if re.search(r"Bootstrap\s*Install|安装引导|Install Bootstrap", t, re.I):
        f=n.get("frame") or n.get("rect") or {}
        if f: cand.append((str(f.get("x")),str(f.get("y")),str(f.get("width")),str(f.get("height"))))
    for v in (n.get("children") or []): walk(v)
for k in ("tree","root","nodes"):
    v=d.get(k)
    if isinstance(v,list):
        for n in v: walk(n)
    elif isinstance(v,dict): walk(v)
if cand: print("\t".join(cand[0]))
PY
)
    if [[ -n $tap ]]; then
      local x y; x=$(printf '%s' "$tap" | cut -f1); y=$(printf '%s' "$tap" | cut -f2)
      say "点击 Bootstrap Install（$x,$y）"
      guest_rpc "$d" input.tap "$(printf '{"x":%s,"y":%s}' "$x" "$y")"
      sleep 4
    fi
    _guest_stat "$d" "/var/jb/Applications/Sileo.app" >/dev/null && return 0
    sleep 3
  done
  return 1
}

cmd_bootstrap_jb() {
  local name='' layout=$JB_LAYOUT_DEFAULT auto_snap='' no_ui=0
  while [[ $# -gt 0 ]]; do
    case $1 in
      --layout) layout=$2; shift ;;
      --auto-snap)
        if [[ ${2:-} == -* || -z ${2:-} ]]; then auto_snap=jb-ready; else auto_snap=$2; shift; fi ;;
      --no-ui) no_ui=1 ;;
      -h|--help) usage; exit 0 ;;
      -*) die "bootstrap-jb: 未知参数 $1" 2 ;;
      *) name=$1 ;;
    esac
    shift
  done
  [[ -n $name ]] || die "用法：$SELF bootstrap-jb <名字> [--layout rootless|roothide] [--auto-snap [标签]]" 2
  case $layout in rootless|roothide) ;; *) die "--layout 只能 rootless 或 roothide" 2 ;; esac
  local d; d=$(need_vm "$name")
  require_running "$d" >/dev/null

  local -a roots=(); mapfile -t roots < <(_jb_roots "$d")
  say "已有引导根：${roots[*]:-无}"
  if [[ ${#roots[@]} -gt 0 ]]; then
    local r found=0
    for r in "${roots[@]}"; do
      [[ -n $(_guest_stat "$d" "$r/Applications/Sileo.app") ]] && found=1
    done
    if (( found )); then
      say "Sileo 已在主屏：越狱引导已完成，跳过"
      guest_rpc "$d" system.uicache >/dev/null || true
      return 0
    fi
    warn "已有 bootstrap 但没看到 Sileo；尝试走一遍 UI Bootstrap Install"
    if (( ! no_ui )) && _jb_ui_bootstrap "$d"; then say "Sileo 已出现"; return 0; fi
    die "引导已装但 Sileo 未完成：打开 Irisin，点 Bootstrap Install（或手动装 Sileo）" 1
  fi

  # 上传离线包（有缓存则离线；没缓存让客机自己下）
  local deb='' args
  if deb=$(fetch_irisin_deb); then
    local remote="/var/root/Library/Caches/vphoned-irisin-$(date +%s).deb"
    say "上传 Irisin 到客机：$remote"
    guest_upload "$d" "$deb" "$remote" >/dev/null || die "上传失败" 1
    args=$(printf '{"layout":"%s","package_path":"%s"}' "$layout" "$remote")
  else
    warn "离线包不可用，客机将自行下载（需客机能上 GitHub）"
    args=$(printf '{"layout":"%s"}' "$layout")
  fi

  say "调用 bootstrap.install（layout=$layout）"
  guest_rpc "$d" bootstrap.install "$args" | head -c 400; echo
  _jb_wait_status "$d" 600 || true

  guest_rpc "$d" system.uicache >/dev/null || true
  if (( ! no_ui )); then
    say "等待 Irisin 主屏 → Bootstrap Install"
    if _jb_ui_bootstrap "$d"; then
      say "Sileo 已安装"
    else
      warn "UI 自动点按未完成；请手动打开 Irisin 点 Bootstrap Install"
    fi
  fi

  if [[ -n $auto_snap ]]; then
    say "自动快照：$auto_snap"
    run_stop "$name" || warn "关机失败，跳过快照"
    snap_tag_ok "$auto_snap"
    snap_create "$d" "$auto_snap"
    run_start "$name" || warn "重新开机失败（可手动 $SELF start $name）"
  fi
}
