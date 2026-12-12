# shellcheck shell=bash
# lib/firmware.sh —— IPSW 目录 / 下载 / 一键 image
# ---------------------------------------------------------------- catalog --
catalog_json() { # device|null -> $CATALOG/ipsw-*.json（24h 缓存）
  local key=$1 url f
  if [[ $key == devices ]]; then
    f=$CATALOG/devices.json; url=https://api.ipsw.me/v4/devices
  else
    f=$CATALOG/device-$key.json; url="https://api.ipsw.me/v4/device/$key?type=ipsw"
  fi
  if [[ -s $f ]] && (( $(date +%s) - $(stat -c %Y "$f") < 86400 )); then printf '%s\n' "$f"; return; fi
  curl -fsSL --retry 3 --connect-timeout 15 "$url" -o "$f.part" || { rm -f "$f.part"; return 1; }
  mv -f "$f.part" "$f"; printf '%s\n' "$f"
}

# 从 ipsw.me JSON 取版本信息："url<TAB>file<TAB>size<TAB>sha256<TAB>buildid<TAB>signed"
ipsw_firmware() {
  local dev=$1 ver=$2 f
  f=$(catalog_json "$dev") || return 1
  python3 - "$f" "$ver" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
want = sys.argv[2]
for fw in data.get("firmwares", []):
    if fw.get("version") != want:
        continue
    url = fw.get("url", "")
    out = [url, url.rsplit("/", 1)[-1], str(fw.get("filesize", 0)), fw.get("sha256sum", ""),
           fw.get("buildid", ""), str(bool(fw.get("signed"))).lower()]
    print("\t".join(out))
    sys.exit(0)
sys.exit(1)
PY
}

ipsw_versions() { # device -> "version<TAB>build<TAB>signed<TAB>size"（从新到旧）
  local f
  f=$(catalog_json "$1") || return 1
  python3 - "$f" <<'PY'
import json, sys
for fw in json.load(open(sys.argv[1])).get("firmwares", []):
    print("\t".join([fw.get("version", ""), fw.get("buildid", ""),
                     "signed" if fw.get("signed") else "unsigned", str(fw.get("filesize", 0))]))
PY
}

ipsw_device_name() {
  local f
  f=$(catalog_json devices) || return 1
  python3 - "$f" "$1" <<'PY'
import json, sys
for d in json.load(open(sys.argv[1])):
    if d.get("identifier") == sys.argv[2]:
        print(d.get("name", "")); break
else: sys.exit(1)
PY
}

# vphone-cli 已验证配对（造机只支持这些）
pair_devices() { [[ -x $VC && -f $JSONQ ]] || return 1; python3 "$JSONQ" devices; }
pair_choices() { [[ -x $VC && -f $JSONQ ]] || return 1; python3 "$JSONQ" choices "$1"; }

pair_resolve() { # device -> 推荐 iOS（TESTED-ON-LINUX 且 recommended）
  pair_choices "$1" 2>/dev/null | awk -F'\t' '$5 ~ /recommended/ && $5 ~ /linux-tested/ { print $1; exit }'
}

pair_cloudos() { # device ios -> cloudOS 版本标签
  pair_choices "$1" 2>/dev/null | awk -F'\t' -v v="$2" '$1==v { print $3; exit }'
}

pair_flags() { # device ios
  pair_choices "$1" 2>/dev/null | awk -F'\t' -v v="$2" '$1==v { print $5; exit }'
}

pair_known() { # device ios -> 0/1
  pair_choices "$1" 2>/dev/null | awk -F'\t' -v v="$2" '$1==v { found=1 } END { exit(found?0:1) }'
}

print_pairings() {
  local dev name
  say "vphone-cli 已验证的机型 / iOS（造机仅限这些配对）"
  pair_devices >/dev/null 2>&1 || { warn "vphone-cli 未编译，无法列兼容表；可先 build"; return 1; }
  while IFS=$'\t' read -r dev name; do
    printf '  %-12s %s\n' "$dev" "$name"
    pair_choices "$dev" | awk -F'\t' '{ printf "      iOS %-8s build %-8s cloudOS %-12s %s\n", $1, $2, $3, $5 }'
  done < <(pair_devices)
}

# ---------------------------------------------------------------- download --
sha256_of() { sha256sum "$1" 2>/dev/null | awk '{print $1}'; }

http_size() { curl -sIL --retry 3 --connect-timeout 15 "$1" 2>/dev/null | tr -d '\r' |
  awk 'tolower($1)=="content-length:" {n=$2} END {if (n>0) print n}'; }

downloaded_ok() { # file size sha
  local f=$1 want_size=$2 want_sha=$3 have
  [[ -s $f ]] || return 1
  have=$(stat -c %s "$f")
  if [[ -n $want_sha && -s $f.sha256-ok ]] && grep -qx "$want_sha  $(basename "$f")" "$f.sha256-ok" 2>/dev/null; then
    return 0
  fi
  if [[ -n $want_size && $have != "$want_size" ]]; then return 1; fi
  if [[ -n $want_sha ]]; then
    info "校验 sha256（$(basename "$f")，稍等）"
    if [[ $(sha256_of "$f") == "$want_sha" ]]; then
      printf '%s  %s\n' "$want_sha" "$(basename "$f")" > "$f.sha256-ok"; return 0
    fi
    return 1
  fi
  return 0
}

download_verified() { # url dest want_size want_sha [retries]
  local url=$1 dest=$2 want_size=${3:-} want_sha=${4:-} retries=${5:-5} have
  mkdir -p "$(dirname "$dest")"
  [[ -n $want_size ]] || want_size=$(http_size "$url" || true)

  if downloaded_ok "$dest" "$want_size" "$want_sha"; then
    say "已就绪：$(basename "$dest")（$(numfmt --to=iec "$(stat -c %s "$dest")")）"
    return 0
  fi
  if [[ -e $dest ]]; then
    have=$(stat -c %s "$dest" 2>/dev/null || echo 0)
    if [[ -n $want_size && $have -lt $want_size ]]; then
      warn "$(basename "$dest") 不完整（$have/$want_size），续传"
      mv -f "$dest" "$dest.part"
    else
      warn "$(basename "$dest") 校验不符，重新下载"
      rm -f "$dest" "$dest.sha256-ok"
    fi
  fi

  local need_gb=$(( (${want_size:-0} + 1073741823) / 1073741824 + 2 ))
  local fg; fg=$(free_gb "$(dirname "$dest")")
  (( fg >= need_gb )) || die "磁盘空间不足：$(dirname "$dest") 剩 ${fg}G，需要约 ${need_gb}G"

  say "下载 $(basename "$dest")${want_size:+ （$(numfmt --to=iec "$want_size")）}"
  local curl_opts=(-L --fail --retry "$retries" --retry-all-errors -C - --connect-timeout 20)
  tty_ok && curl_opts+=(--progress-bar) || curl_opts+=(-sS)
  until curl "${curl_opts[@]}" -o "$dest.part" "$url"; do
    if [[ -n $want_size && $(stat -c %s "$dest.part" 2>/dev/null || echo 0) -ge $want_size ]]; then break; fi
    warn "下载中断，10 秒后续传（Ctrl+C 停；再跑也会续传）"
    sleep 10
  done
  [[ -s $dest.part ]] || die "下载失败：$url"
  if [[ -n $want_size && $(stat -c %s "$dest.part") != "$want_size" ]]; then
    die "$(basename "$dest") 大小不符（$(stat -c %s "$dest.part") != $want_size），保留 .part 可续传"
  fi
  mv -f "$dest.part" "$dest"
  downloaded_ok "$dest" "$want_size" "$want_sha" || die "$(basename "$dest") 校验失败"
  say "完成：$dest"
}

pick_version_ui() { # $1=device -> IOS
  local dev=$1 v build suf sz pick i=0 def=0
  local -a vs=()
  echo "iOS 版本（$dev，最新 25 个；signed=可激活）：" >&2
  while IFS=$'\t' read -r v build suf sz; do
    i=$((i+1)); (( i > 25 )) && break
    vs+=("$v")
    printf ' %2d) %-10s %-10s %-8s %8s\n' "$i" "$v" "$build" "$suf" "$(numfmt --to=iec "$sz" 2>/dev/null || echo "$sz")" >&2
  done < <(ipsw_versions "$dev")
  [[ ${#vs[@]} -gt 0 ]] || die "ipsw.me 没有 $dev 的固件列表"
  def=$(pair_resolve "$dev" 2>/dev/null || true)
  [[ -n $def ]] && for j in "${!vs[@]}"; do [[ ${vs[$j]} == "$def" ]] && def=$((j+1)); done
  [[ $def =~ ^[0-9]+$ ]] || def=1
  printf ' 默认 %d（直接回车）\n' "$def" >&2
  local p; read -r -p "Choice: " p || p=""
  [[ -z $p ]] && p=$def
  [[ $p =~ ^[0-9]+$ ]] && (( p >= 1 && p <= ${#vs[@]} )) || die "没有这个选项"
  IOS=${vs[$((p-1))]}
}

# fetch 的配对信息：优先 vphone-cli 的 fw catalog（iOS + cloudOS URL），退回 ipsw.me
fw_pair() { # device ios -> "ios_file<TAB>ios_url<TAB>ios_size\ncloud_file<TAB>cloud_url"
  [[ -x $VC && -f $GETFW ]] || return 1
  python3 "$GETFW" "$VC" "$1" "$2" "" 2>/dev/null
}

cmd_fetch() {
  local dev='' ios='' cloud_arg='' force=0 list=0 sha_arg='' retries=5 dry=0
  while [[ $# -gt 0 ]]; do
    case $1 in
      --device) dev=$2; shift ;;
      --ios|--version) ios=$2; shift ;;
      --cloudos) cloud_arg=$2; shift ;;       # URL 或本地路径
      --sha256) sha_arg=$2; shift ;;
      --retries) retries=$2; shift ;;
      --dry-run) dry=1 ;;
      --force) force=1 ;;
      --list) list=1 ;;
      -h|--help) usage; exit 0 ;;
      *) die "fetch: 未知参数 $1" ;;
    esac; shift
  done
  ensure_dirs

  if (( list )); then
    print_pairings || true
    echo
    say "ipsw.me 可下载的 iOS 版本（任选，但造机只支持上表配对）"
    local d name
    while IFS=$'\t' read -r d name; do
      printf '  %-12s %-22s %s\n' "$d" "$name" "$(ipsw_versions "$d" | head -1 | awk -F'\t' '{print "最新 "$1" ("$2")"}')"
    done < <(pair_devices 2>/dev/null || printf 'iPhone17,3\tiPhone 16\n')
    return 0
  fi

  if [[ -z $dev ]]; then
    tty_ok || die "非交互模式请给 --device 和 --ios（--list 看可选）"
    pick_pairing_ui; dev=$DEV; ios=$IOS
  fi
  if [[ -z $ios ]]; then
    if tty_ok; then
      pick_version_ui "$dev"; ios=$IOS
    else
      ios=$(pair_resolve "$dev" 2>/dev/null || true)
      [[ -n $ios ]] || die "请给 --ios"
    fi
  fi
  if ! pair_known "$dev" "$ios"; then
    warn "$dev + iOS $ios 不在 vphone-cli 已验证配对：能下载，但造机需要已验证配对（$SELF list）"
  fi

  local ios_file='' ios_url='' ios_size='' cloud_file='' cloud_url='' _build='' _signed=''
  local resolved
  if resolved=$(fw_pair "$dev" "$ios" 2>/dev/null); then
    IFS=$'\t' read -r ios_file ios_url ios_size < <(printf '%s\n' "$resolved" | sed -n 1p)
    IFS=$'\t' read -r cloud_file cloud_url < <(printf '%s\n' "$resolved" | sed -n 2p)
  fi
  local fwinfo=''
  fwinfo=$(ipsw_firmware "$dev" "$ios" 2>/dev/null) || die "ipsw.me 没有 $dev 的 iOS $ios"
  IFS=$'\t' read -r ios_url ios_file ios_size ios_sha _build _signed <<< "$fwinfo"
  [[ -n $sha_arg ]] && ios_sha=$sha_arg

  say "镜像：$dev  iOS $ios"
  info "IPSW：$ios_file  ${ios_sha:+sha256=${ios_sha:0:16}…}"

  local ios_dest=$CACHE/$ios_file
  if (( force )); then rm -f "$ios_dest" "$ios_dest.sha256-ok"; fi
  if (( dry )); then
    say "dry-run：只解析计划，不下载"
    info "IPSW ：$ios_file"
    info "URL  ：$ios_url"
    [[ -n $ios_sha ]] && info "sha256：$ios_sha"
    info "目标 ：$ios_dest"
    if [[ -s $ios_dest ]]; then info "状态 ：已缓存"; else info "状态 ：需下载（${ios_size:-未知大小}）"; fi
    if [[ -n $cloud_arg ]]; then
      info "cloudOS：$CACHE/$(basename "$cloud_arg")（本地/URL：$cloud_arg）"
    elif [[ -n $cloud_url ]]; then
      info "cloudOS：$CACHE/$cloud_file  $cloud_url"
    else
      info "cloudOS：由缓存决定（create 时复用）"
    fi
    return 0
  fi
  download_verified "$ios_url" "$ios_dest" "$ios_size" "$ios_sha" "$retries"

  # cloudOS
  local cloud_dest=''
  if [[ -n $cloud_arg ]]; then
    if [[ -f $cloud_arg ]]; then
      cloud_file=$(basename "$cloud_arg"); cloud_dest=$CACHE/$cloud_file
      [[ $cloud_arg -ef $cloud_dest ]] || { say "复制 cloudOS 到缓存"; cp -f "$cloud_arg" "$cloud_dest.part" && mv -f "$cloud_dest.part" "$cloud_dest"; }
    else
      cloud_url=$cloud_arg; cloud_file=$(basename "$cloud_arg"); cloud_dest=$CACHE/$cloud_file
      download_verified "$cloud_url" "$cloud_dest" "" ""
    fi
  elif [[ -n $cloud_url ]]; then
    cloud_dest=$CACHE/$cloud_file
    download_verified "$cloud_url" "$cloud_dest" "" ""
  else
    # 退回：缓存里已有一份 cloudOS
    cloud_dest=$(find "$CACHE" -maxdepth 1 -name 'cloudOS-*.ipsw' -print -quit 2>/dev/null || true)
    [[ -n $cloud_dest ]] && warn "fw catalog 没给 cloudOS URL；复用缓存 $(basename "$cloud_dest")"
  fi

  [[ -n ${ios_dest:-} && -s $ios_dest ]] || die "IPSW 不在缓存"
  [[ -n $cloud_dest && -s $cloud_dest ]] || warn "cloudOS 未就绪：create 时可能要从 cloudOS 提取 GPU 驱动（20-30 分钟）"
  echo
  say "下载完成"
  info "IPSW ：$ios_dest"
  [[ -n $cloud_dest ]] && info "cloudOS：$cloud_dest"
  info "造机：$SELF create <名字> --device $dev --ios $ios"
}

# ---------------------------------------------------------------- menus ----
pick_pairing_ui() { # 设置全局 dev ios
  local -a lines=()
  local i dev ios name
  while IFS=$'\t' read -r dev name; do
    while IFS=$'\t' read -r ios _build _cloud _preset flags; do
      [[ $flags == *linux-tested* ]] && lines+=("$dev|$ios|$name|$flags")
    done < <(pair_choices "$dev")
  done < <(pair_devices)

  [[ ${#lines[@]} -gt 0 ]] || die "没有已验证配对（先 build，或 $SELF list 看缓存）"
  echo "选择机型 / iOS（推荐 26.6.2，最新且已端到端验证）：" >&2
  local k=0
  for i in "${!lines[@]}"; do
    IFS='|' read -r dev ios name flags <<< "${lines[$i]}"
    printf ' %2d) %-12s %-24s iOS %-8s %s\n' $((i+1)) "$dev" "$name" "$ios" "$flags" >&2
    [[ $flags == *recommended* && $flags == *linux-tested* ]] && k=$i
  done
  printf ' 默认 %d（直接回车）\n' $((k+1)) >&2
  local pick
  read -r -p "Choice: " pick || pick=""
  [[ -z $pick ]] && pick=$((k+1))
  [[ $pick =~ ^[0-9]+$ ]] && (( pick>=1 && pick<=${#lines[@]} )) || die "没有这个选项"
  IFS='|' read -r dev ios name flags <<< "${lines[$((pick-1))]}"
  DEV=$dev IOS=$ios
}

cmd_image() {
  local dev='' ios='' name='' scale=1 yes=0 start_mode=ask snap=1
  while [[ $# -gt 0 ]]; do
    case $1 in
      --device) dev=$2; shift ;;
      --ios|--version) ios=$2; shift ;;
      --name) name=$2; shift ;;
      --scale) scale=$2; shift ;;
      --yes|-y) yes=1 ;;
      --start) start_mode=yes ;;
      --no-start) start_mode=no ;;
      --no-snapshot) snap=0 ;;
      -h|--help) usage; exit 0 ;;
      *) die "image: 未知参数 $1" ;;
    esac; shift
  done
  (( yes )) && ASSUME_YES=1

  artifacts >/dev/null 2>&1 || { say "编译产物不全，先 build"; cmd_build; }

  if [[ -z $dev || -z $ios ]]; then
    if [[ $ASSUME_YES == 1 ]] || ! tty_ok; then
      dev=${dev:-iPhone17,3}; ios=${ios:-$(pair_resolve "$dev")}
      warn "非交互默认 $dev / iOS $ios"
    else
      pick_pairing_ui; dev=$DEV; ios=$IOS
    fi
  fi
  pair_known "$dev" "$ios" || die "$dev + iOS $ios 不在 vphone-cli 已验证配对（$SELF list 看可选）"
  if [[ -z $name ]]; then
    local base="vphone-${dev//,/-}-${ios//./}" n=1
    name=$base
    while [[ -e $VMS/$name || -e $LEGACY_DEVICES/$name ]]; do n=$((n+1)); name="$base-$n"; done
  fi

  say "一键制作：$dev  iOS $ios  名字：$name"
  cmd_doctor || die "体检不过，先修上面标红的问题"
  echo
  cmd_fetch --device "$dev" --ios "$ios"
  echo
  local -a cargs=("$name" --device "$dev" --ios "$ios" --scale "$scale")
  case $start_mode in
    yes) cargs+=(--start) ;;
    no)  cargs+=(--no-start) ;;
  esac
  (( snap )) || cargs+=(--no-snapshot)
  cmd_create "${cargs[@]}" || die "造机阶段失败"
  echo
  say "全部完成：$name"
  info "状态：$SELF status $name"
  info "开机：$SELF start $name"
  info "关机：$SELF stop  $name"
}

