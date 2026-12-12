# shellcheck shell=bash
# lib/pkg.sh —— Phase 1.5 应用 / 插件安装：IPA（appinst）、DEB（dpkg -i）
IPA_PY=$LIB/ipa.py

_guest_tmp() { printf '/var/root/Library/Caches/iosvm-%s-%s' "$1" "$(date +%s)-$RANDOM"; }

_cmd_install_one() { # vm ipa
  local d=$1 ipa=$2
  say "检查 IPA：$(basename "$ipa")"
  local json rc=0
  json=$(python3 "$IPA_PY" inspect "$ipa" 2>&1) || rc=$?
  if (( rc != 0 )); then
    warn "$json"
    if (( rc == 4 )); then
      die "封装加密（cryptid != 0，FairPlay）——此 IPA 只能在已装 FairPlay 工具的环境处理，vphoned 的 appinst 会失败" 4
    fi
    die "IPA 无效：$json" 1
  fi
  local bundle; bundle=$(printf '%s' "$json" | json_get 'r["bundle_id"]')
  info "Bundle ID：$bundle（cryptid=$(printf '%s' "$json" | json_get 'r["cryptid"]')）"

  # 安装前确认 SpringBoard 守护超时已放宽（避免大 App 安装被 watchdog 杀掉）
  local scale
  scale=$(guest_rpc "$d" settings.get '{"domain":"com.apple.SpringBoard","key":"FBLaunchWatchdogScale"}' 2>/dev/null | json_get 'r.get("value")' 2>/dev/null || true)
  if [[ -z $scale || $scale != 10 ]]; then
    warn "FBLaunchWatchdogScale=${scale:-缺失}（建议 10；大 IPA 安装可能超时）"
    guest_rpc "$d" settings.set '{"domain":"com.apple.SpringBoard","key":"FBLaunchWatchdogScale","value":10}' >/dev/null 2>&1 && \
      info "已设置 FBLaunchWatchdogScale=10" || dim "  （settings.set 不支持，跳过）"
  else
    info "FBLaunchWatchdogScale=10 ✓"
  fi

  local remote; remote=$(_guest_tmp ipa)
  say "上传到客机：$remote"
  guest_upload "$d" "$ipa" "$remote" >/dev/null || die "上传 IPA 失败" 1

  say "apps.install → $bundle"
  guest_rpc "$d" apps.install "$(printf '{"path":"%s"}' "$remote")" | head -c 300; echo
  guest_rpc "$d" system.uicache >/dev/null || true
  info "安装完成：$bundle"
}

cmd_install() {
  local name='' launch=0
  local -a files=()
  while [[ $# -gt 0 ]]; do
    case $1 in
      --launch) launch=1 ;;
      -h|--help) usage; exit 0 ;;
      -*) die "install: 未知参数 $1" 2 ;;
      *) if [[ -z $name ]]; then name=$1; else files+=("$1"); fi ;;
    esac
    shift
  done
  [[ -n $name && ${#files[@]} -gt 0 ]] || die "用法：$SELF install <名字> <app.ipa>… [--launch]" 2
  local d f; d=$(need_vm "$name")
  require_running "$d" >/dev/null
  for f in "${files[@]}"; do
    [[ -s $f ]] || die "没找到 IPA：$f" 2
    _cmd_install_one "$d" "$f"
    if (( launch )); then
      local b; b=$(python3 "$IPA_PY" inspect "$f" | json_get 'r["bundle_id"]')
      say "启动 $b"
      guest_rpc "$d" apps.launch "$(printf '{"bundle_id":"%s"}' "$b")" | head -c 200; echo
    fi
  done
}

cmd_apps() {
  local name=${1:-}; [[ -n $name ]] || { echo "本机 VM："; cmd_status; die "用法：$SELF apps <名字>" 2; }
  local d; d=$(need_vm "$name"); require_running "$d" >/dev/null
  say "已安装应用（$name）"
  guest_rpc "$d" apps.list | python3 -c '
import json,sys
d=json.load(sys.stdin)
apps=(d.get("result") or {}).get("apps") or []
for a in apps:
    print("  %-42s %s" % (a.get("bundle_id","?"), a.get("name") or a.get("display_name") or ""))
print("  共 %d 个" % len(apps))'
}

cmd_uninstall() {
  local name=${1:-} bundle=${2:-} yes=0
  shift 2 2>/dev/null || true
  while [[ $# -gt 0 ]]; do case $1 in --yes|-y) yes=1;; -*) die "uninstall: 未知参数 $1" 2;; *) die "uninstall: 多余参数 $1" 2;; esac; shift; done
  [[ -n $name && -n $bundle ]] || die "用法：$SELF uninstall <名字> <bundle-id> [--yes]" 2
  local d; d=$(need_vm "$name"); require_running "$d" >/dev/null
  if (( ! yes )); then
    if tty_ok; then
      read -r -p "确定卸载 $bundle？[y/N] " a; [[ $a == y || $a == Y ]] || { say "取消"; return 0; }
    else
      die "非交互卸载需加 --yes" 2
    fi
  fi
  guest_rpc "$d" apps.uninstall "$(printf '{"bundle_id":"%s","force":true}' "$bundle")" | head -c 300; echo
  guest_rpc "$d" system.uicache >/dev/null || true
  say "已卸载：$bundle"
}

_jb_root() { # vm -> 第一个可用引导根（含 usr/bin/dpkg）
  local d=$1 r
  while IFS= read -r r; do
    [[ -n $r ]] || continue
    [[ -n $(_guest_stat "$d" "$r/usr/bin/dpkg") ]] && { printf '%s\n' "$r"; return 0; }
  done < <(_jb_roots "$d" 2>/dev/null || true)
  return 1
}

cmd_install_deb() {
  local name='' respring=0
  local -a files=()
  while [[ $# -gt 0 ]]; do
    case $1 in
      --respring) respring=1 ;;
      -h|--help) usage; exit 0 ;;
      -*) die "install-deb: 未知参数 $1" 2 ;;
      *) if [[ -z $name ]]; then name=$1; else files+=("$1"); fi ;;
    esac
    shift
  done
  [[ -n $name && ${#files[@]} -gt 0 ]] || die "用法：$SELF install-deb <名字> <x.deb>… [--respring]" 2
  local d; d=$(need_vm "$name"); require_running "$d" >/dev/null

  # 越狱根探测：/var/jb 或 .jbroot-*
  local root='' r
  root=$(_jb_root "$d" || true)
  if [[ -z $root ]]; then
    if [[ -n $(_guest_stat "$d" "/var/jb/usr/bin/dpkg") ]]; then root=/var/jb
    else die "客机没有 dpkg（先 bootstrap-jb）" 3; fi
  fi
  info "引导根：$root"

  local f remote rc=0
  for f in "${files[@]}"; do
    [[ -s $f ]] || die "没找到 deb：$f" 2
    remote=$(_guest_tmp deb)
    say "上传到客机：$remote"
    guest_upload "$d" "$f" "$remote" >/dev/null || die "上传失败" 1
    say "dpkg -i $(basename "$f")"
    local out
    out=$(guest_rpc "$d" script.eval "$(python3 - "$root" "$remote" <<'PY'
import json,sys
root,path=sys.argv[1],sys.argv[2]
src='''var dpkg = "%s/usr/bin/dpkg";
var r = proc.run(dpkg, ["-i", "%s"]);
print("EXIT " + r.exit_code);
console.print(r.stdout || "");
console.print(r.stderr || "");
''' % (root,path)
print(json.dumps({"source": src, "timeout_ms": 120000}))
PY
)" 2>&1)
    printf '%s\n' "$out" | python3 -c 'import json,sys
try:
    d=json.load(sys.stdin); r=d.get("result",{})
    print((r.get("output") or "").strip()[:2000])
except Exception: pass'
    printf '%s' "$out" | grep -q '"EXIT 0"' || rc=1
    [[ $remote == *Caches* ]] && guest_eval "$d" "try{fs.remove(\"$remote\");print(\"cleaned\");}catch(e){}" 15000 >/dev/null 2>&1 || true
    (( rc == 0 )) || break
  done

  if (( rc != 0 )); then
    warn "dpkg 失败，尝试 apt-get -f install -y 补依赖"
    guest_rpc "$d" script.eval "$(python3 - "$root" <<'PY'
import json,sys
root=sys.argv[1]
src='''var apt = "%s/usr/bin/apt-get";
try { var r = proc.run(apt, ["-f","install","-y"]); print("APT " + r.exit_code); console.print(r.stdout||""); console.print(r.stderr||""); }
catch (e) { print("APT-MISSING " + e); }
''' % root
print(json.dumps({"source": src, "timeout_ms": 300000}))
PY
)" | head -c 1200 || true
    die "DEB 安装失败（看上面 dpkg 输出）" 1
  fi

  guest_rpc "$d" system.uicache >/dev/null || true
  if (( respring )); then
    say "Respring（重启桌面）"
    guest_rpc "$d" system.respring >/dev/null || warn "respring 失败"
  fi
  say "DEB 安装完成"
}
