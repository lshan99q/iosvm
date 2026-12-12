# shellcheck shell=bash
# lib/network.sh —— 网络四层体检 / 代理设置 / DNS 修复
PREF_PATH=/var/preferences/SystemConfiguration/preferences.plist

_net_addrs() { # vm_dir -> en0 的 ipv4 地址（每行一个）
  guest_rpc "$1" device.network | python3 -c '
import json,sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
r=d.get("result") or {}
al=r.get("addresses") or []
out=[]
for a in al:
    if isinstance(a,str):
        parts=a.split()
        if len(parts)==2 and parts[0]=="en0" and ":" not in parts[1]: out.append(parts[1])
    elif isinstance(a,dict):
        if a.get("interface")=="en0" and a.get("family")=="ipv4": out.append(a.get("address"))
for x in out: print(x)
'
}

cmd_net_check() {
  local name=${1:-}; [[ -n $name ]] || die "用法：$SELF net-check <名字>" 2
  local d; d=$(need_vm "$name")
  local fails=0 pid
  pid=$(vm_running "$d") || { die "VM 没在运行：$name（先 start）" 1; }

  say "L1 主机侧：QEMU 是否编译了 slirp(user) 网络后端"
  if "$QEMU_BIN" -machine none -netdev help 2>/dev/null | grep -qw user; then info "PASS  -netdev user 可用"; else
    warn "FAIL  QEMU 不含 user 网络后端（需 --enable-slirp）"; fails=$((fails+1)); fi

  say "L2 启动参数：NIC / 网络后端"
  if tr '\0' '\n' < "/proc/$pid/cmdline" | grep -q -- '-netdev\|-nic'; then
    info "PASS  显式网络参数：$(tr '\0' ' ' < "/proc/$pid/cmdline" | grep -o -- '-netdev [^ ]*\|-nic [^ ]*' | head -1)"
  else
    info "PASS  vresearch101 机器自动创建 virtio-net-pci（隐式 slirp，10.0.2.x）"
  fi

  say "L3 客机侧：en0 是否拿到 10.0.2.15"
  local addr; addr=$(_net_addrs "$d" | head -1)
  if [[ -z $addr ]]; then warn "FAIL  en0 没有 IPv4 地址"; fails=$((fails+1))
  elif [[ $addr == 169.254.* ]]; then warn "FAIL  en0 是链路本地 $addr（DHCP 未通）"; fails=$((fails+1))
  else info "PASS  en0 = $addr"; fi

  say "L4 客机侧：DNS 解析 captive.apple.com"
  if guest_rpc "$d" network.resolve '{"host":"captive.apple.com","timeout_ms":15000}' | json_get 'r.get("status","")' 2>/dev/null | grep -qx resolved; then
    info "PASS  DNS 解析成功"
  else warn "FAIL  DNS 解析失败（net-fix 或 --dns 223.5.5.5）"; fails=$((fails+1)); fi

  say "L5 客机侧：TCP 443 到 captive.apple.com（出口链路）"
  local l5
  l5=$(timeout 75 python3 "$GUEST_PY" --vm "$d" rpc network.resolve '{"host":"captive.apple.com","port":443,"timeout_ms":30000}' 2>&1 || true)
  if printf '%s' "$l5" | grep -q '"status": *"resolved"'; then info "PASS  TCP 443 可连"
  elif printf '%s' "$l5" | grep -qi 'refused\|timeout\|error'; then warn "WARN  TCP 443 未通：$(printf '%s' "$l5" | head -c 160)"
  else warn "WARN  TCP 443 未验证（$l5 前 160 字）"; fi

  echo
  if (( fails )); then die "网络体检未通过：$fails 项 FAIL" 1; else say "网络体检通过（10.0.2.15 / slirp 链路正常）"; fi
}

_fix_dns() { # vm_dir
  local d=$1
  say "尝试修正 DNS：en0 设为手动 IP + DNS $IOSVM_DNS"
  local js
  js=$(cat <<JS
var cur = api("network.ipv4.get", {interface: "en0"}).result;
var addrs = cur.addresses || cur.ipv4 || [];
var addr = null, mask = "255.255.255.0", router = "10.0.2.2";
if (addrs.length) { addr = addrs[0].address; mask = addrs[0].netmask || addrs[0].subnet_mask || mask; }
var r = api("network.ipv4.set", {interface:"en0", method:"manual", address: addr || "10.0.2.15", subnet_mask: mask, router: router, dns: "$IOSVM_DNS"});
print(JSON.stringify(r));
JS
)
  guest_eval "$d" "$js" 30000
}

cmd_net_fix() {
  local name='' dns=''
  while [[ $# -gt 0 ]]; do case $1 in --dns) dns=$2; shift;; -*) die "net-fix: 未知参数 $1" 2;; *) name=$1;; esac; shift; done
  [[ -n $name ]] || die "用法：$SELF net-fix <名字> [--dns 223.5.5.5]" 2
  local d; d=$(need_vm "$name")
  require_running "$d" >/dev/null
  [[ -n $dns ]] && IOSVM_DNS=$dns
  _fix_dns "$d"
  sleep 2
  guest_rpc "$d" network.resolve '{"host":"captive.apple.com","timeout_ms":8000}' | head -c 200; echo
}

# net-proxy：直接改客机 preferences.plist 的 en0 Proxies，然后通知 configd 重载
cmd_net_proxy() {
  local name='' value=''
  while [[ $# -gt 0 ]]; do case $1 in -*) die "net-proxy: 未知参数 $1" 2;; *) if [[ -z $name ]]; then name=$1; else value=$1; fi;; esac; shift; done
  [[ -n $name && -n $value ]] || die "用法：$SELF net-proxy <名字> <http://10.0.2.2:8080|off>" 2
  local d; d=$(need_vm "$name")
  require_running "$d" >/dev/null

  local host='' port='' mode=on
  if [[ $value == off ]]; then mode=off
  elif [[ $value =~ ^https?://([^/:]+)(:([0-9]+))?/?$ ]]; then host=${BASH_REMATCH[1]}; port=${BASH_REMATCH[3]:-8080}
  else die "代理格式：http://10.0.2.2:8080 或 off" 2; fi

  # 1) 备份原文件（base64）
  local bk
  bk=$(guest_rpc "$d" files.read "$(printf '{"path":"%s"}' "$PREF_PATH")" | python3 -c 'import json,sys,base64;d=json.load(sys.stdin).get("result",{});print(base64.b64decode(d.get("base64","")).decode("latin-1"))' )
  local bkfile=$d/backup/preferences.plist.$(date +%Y%m%d-%H%M%S)
  mkdir -p "$d/backup"
  printf '%s' "$bk" > "$bkfile"; cp -a "$bkfile" "$d/backup/preferences.plist.original" 2>/dev/null || true
  info "已备份：$bkfile"

  # 2) 改 plist（python，二进制 plist 自动识别）
  python3 - "$bkfile" "$mode" "$host" "$port" <<'PY'
import plistlib, sys
path, mode, host, port = sys.argv[1:5]
with open(path, 'rb') as f:
    p = plistlib.load(f)
cur = p.get('CurrentSet', '')
s = p['Sets'][cur]['Network']['Service']
targets = []
for uuid, ref in s.items():
    link = ref.get('__LINK__', '')
    ns = p['NetworkServices'][link.split('/')[-1]]
    if ns.get('Interface', {}).get('DeviceName') == 'en0':
        targets.append(ns)
if not targets:
    raise SystemExit('找不到 en0 NetworkService')
for ns in targets:
    pr = dict(ns.get('Proxies') or {})
    pr.setdefault('ExceptionsList', ['*.local', '169.254/16'])
    if mode == 'off':
        for k in ('HTTPEnable','HTTPProxy','HTTPPort','HTTPSEnable','HTTPSProxy','HTTPSPort','ProxyAutoConfigEnable','ProxyAutoConfigURLString'):
            pr.pop(k, None)
    else:
        pr.update({'HTTPEnable': 1, 'HTTPProxy': host, 'HTTPPort': int(port),
                   'HTTPSEnable': 1, 'HTTPSProxy': host, 'HTTPSPort': int(port)})
    pr.setdefault('FTPPassive', 1)
    ns['Proxies'] = pr
with open(path, 'wb') as f:
    plistlib.dump(p, f, fmt=plistlib.FMT_BINARY)
print('rewritten', len(targets), 'service(s)')
PY

  # 3) 上传回去
  guest_upload "$d" "$bkfile" "$PREF_PATH" >/dev/null
  say "已写入客机 $PREF_PATH"

  # 4) 让 configd 重载偏好
  guest_eval "$d" 'var r = proc.run("/usr/bin/killall", ["-HUP","configd"]); print("killall rc=" + r.exit_code);' 15000 || \
    warn "killall configd 失败（重启 VM 后生效）"
  sleep 1

  # 5) 回读校验
  if guest_rpc "$d" files.plist "$(printf '{"path":"%s"}' "$PREF_PATH")" | grep -q '"HTTPProxy"'; then
    info "校验：客机已看到 HTTPProxy 配置"
  elif [[ $mode == off ]]; then info "校验：代理字段已清除"
  else warn "回读未见 HTTPProxy（configd 可能需要重启）"; fi
  info "撤销：net-proxy $name off（原文件备份在 $d/backup/）"
}
