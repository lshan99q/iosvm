# shellcheck shell=bash
# lib/vm.sh —— VM 创建 / 起停 / 快照 / 克隆 / 列表
# ---------------------------------------------------------------- create ---
snapshot_save() { # name（要求已停机）
  local name=$1 d overlay
  d=$(vm_dir "$name") || die "VM 不存在：$name"
  [[ -e $d/Disk.img ]] || die "缺 $d/Disk.img"
  if vm_running "$d" >/dev/null; then die "VM 还在跑，先 stop 再做快照" 1; fi
  chmod 444 "$d/Disk.img"
  overlay=$d/Disk.qcow2
  if [[ -e $overlay ]]; then
    say "快照已存在：$overlay"
  else
    qemu-img create -q -f qcow2 -F raw -b "$d/Disk.img" "$overlay"
    printf '%s\n' "$(date -Is)" > "$d/.snapshot-created"
  fi
  say "快照就绪：Disk.img 只读 + Disk.qcow2 覆盖层（$overlay）"
}

snapshot_reset() { # name
  local name=$1 d
  d=$(vm_dir "$name") || die "VM 不存在：$name"
  if vm_running "$d" >/dev/null; then
    say "先关机再重置快照"
    run_stop "$name" || true
  fi
  rm -f "$d/Disk.qcow2" "$d/.snapshot-created"
  snapshot_save "$name"
}

run_stop() { # name
  local name=$1 d; d=$(vm_dir "$name") || die "VM 不存在：$name"
  if ! vm_running "$d" >/dev/null; then say "VM 没在运行：$name"; return 0; fi
  export VSETUP_CACHE=$CACHE VSETUP_DEVICES=$(dirname "$d") VSETUP_RELEASE=$RELEASE
  "$SRC/setup/start-vm.sh" --stop "$name" 2>&1 | tee -a "$LOGS/stop-$name.log"
}

run_start() { # name [passthrough...]
  local name=$1; shift
  local d; d=$(vm_dir "$name") || die "VM 不存在：$name"
  export VSETUP_CACHE=$CACHE VSETUP_DEVICES=$(dirname "$d") VSETUP_RELEASE=$RELEASE
  "$SRC/setup/start-vm.sh" "$name" "$@" 2>&1 | tee -a "$LOGS/start-$name.log"
}

create_one() { # name dev ios scale retries dry
  local name=$1 dev=$2 ios=$3 scale=$4 retries=$5 dry=$6
  local d=$VMS/$name log
  log=$LOGS/create-$name-$(date +%Y%m%d-%H%M%S).log
  : > "$log"
  mkdir -p "$VMS"
  export VSETUP_CACHE=$CACHE VSETUP_DEVICES=$VMS VSETUP_RELEASE=$RELEASE
  local -a args=(--device "$dev" --ios "$ios" --name "$name" --scale "$scale")
  (( dry )) && args+=(--dry-run)

  # 缓存里没有就顺手下载（一键）
  local i=0 rc=1
  while (( i <= retries )); do
    (( i > 0 )) && warn "第 $i 次重试（从状态文件续跑）"
    set +e
    "$SRC/setup/create-vm.sh" "${args[@]}" -y 2>&1 | tee -a "$log"
    rc=${PIPESTATUS[0]}
    set -e
    if (( rc == 0 )); then break; fi
    if [[ -f $VMS/$name/.create-state ]] && grep -qx booted "$VMS/$name/.create-state"; then rc=0; break; fi
    if [[ -s $log ]] && grep -qiE 'already exists|已经存在' "$log"; then
      die "$VMS/$name 已存在；换 --name，或删掉它（先确认）"
    fi
    warn "create 失败（rc=$rc），日志：$log"
    i=$(( i + 1 ))
  done
  (( rc == 0 )) || die "造机失败（重试 $retries 次后）；日志：$log"
  if (( dry )); then say "干跑完成，未实际造机（日志：$log）"; return 0; fi
  d=$VMS/$name
  [[ -f $d/Disk.img ]] || die "造机流程返回成功但缺 $d/Disk.img"
  echo
  say "系统文件已就绪：$d"
  info "大小：$(du -sh "$d" 2>/dev/null | awk '{print $1}')"
  printf '%s\n' "$dev" > "$d/.iosvm-device"
  printf '%s\n' "$ios" > "$d/.iosvm-ios"
}


prompt_start() { # name
  local name=$1 d; d=$(vm_dir "$name") || return 1
  if vm_running "$d" >/dev/null; then
    warn "VM 已在运行：$name"
    return 0
  fi
  if ! tty_ok && [[ $ASSUME_YES != 1 ]]; then
    say "非交互模式：已做好但不自动开机（加 --start 或交互运行 $SELF start $name）"
    return 0
  fi
  if ask_yes "镜像做好啦。现在启动这台 iOS 虚拟机吗？" y; then
    run_start "$name"
    say "已启动：$name（关窗口即关机）"
  else
    say "好的，先不开机。之后：$SELF start $name"
  fi
}


cmd_create() {
  local name=${1:-} dev='' ios='' scale=1 retries=2 dry=0 snap=1 auto_start=ask
  [[ -n $name && $name != -* ]] && shift || name=''
  while [[ $# -gt 0 ]]; do
    case $1 in
      --device) dev=$2; shift ;;
      --ios|--version) ios=$2; shift ;;
      --scale) scale=$2; shift ;;
      --retries) retries=$2; shift ;;
      --dry-run) dry=1 ;;
      --start) auto_start=yes ;;
      --no-start) auto_start=no ;;
      --no-snapshot) snap=0 ;;
      -h|--help) usage; exit 0 ;;
      *) die "create: 未知参数 $1" ;;
    esac; shift
  done
  [[ -n $name ]] || die "用法：$SELF create <名字> [--device …] [--ios …]"
  [[ -n $dev ]] || die "请给 --device"
  [[ -n $ios ]] || ios=$(pair_resolve "$dev" || true)
  [[ -n $ios ]] || die "请给 --ios"

  pair_known "$dev" "$ios" || die "$dev + iOS $ios 不在 vphone-cli 已验证配对；$SELF list 看可选"
  pair_flags "$dev" "$ios" | grep -q linux-tested || warn "该配对未经 Linux 端到端验证（$*），可能起不来"

  artifacts >/dev/null 2>&1 || die "编译产物不全：先 $SELF build"

  # 一键：缓存缺镜像就先下载
  local want_ios want_cloud entry
  if entry=$(fw_pair "$dev" "$ios" 2>/dev/null); then
    want_ios=$(printf '%s\n' "$entry" | sed -n 1p | cut -f1)
    want_cloud=$(printf '%s\n' "$entry" | sed -n 2p | cut -f1)
  fi
  if [[ -n ${want_ios:-} && ! -s $CACHE/$want_ios ]]; then
    say "缓存缺 IPSW，先下载"
    cmd_fetch --device "$dev" --ios "$ios"
  fi
  if [[ -n ${want_cloud:-} && ! -s $CACHE/$want_cloud ]]; then
    warn "缓存缺 cloudOS（$want_cloud）：create 会尝试从 cloudOS 提取 GPU 驱动，可能 20-30 分钟"
  fi

  ensure_dirs
  create_one "$name" "$dev" "$ios" "$scale" "$retries" "$dry"
  (( dry )) && { say "干跑完成，未实际造机"; return 0; }

  # 收尾：关机 → 快照 → 问是否启动
  if (( snap )); then
    say "首启已完成，先安全关机并做快照（保护原始磁盘）"
    if run_stop "$name"; then
      snapshot_save "$name" || warn "快照失败，VM 仍可直接启动"
    else
      warn "关机没完成，跳过快照（避免半开启的磁盘被盖层引用）；稍后：$SELF stop $name && $SELF snapshot save $name"
    fi
  fi

  case $auto_start in
    yes) run_start "$name"; say "已启动：$name" ;;
    no)  say "已就绪，未启动。开机：$SELF start $name" ;;
    ask) if (( snap )) || ! vm_running "$name" >/dev/null; then prompt_start "$name"; fi ;;
  esac
}

# ---------------------------------------------------------------- status ---
cmd_status() {
  local name=${1:-} d state dev ios pid
  local -a roots=("$VMS")
  [[ -d $LEGACY_DEVICES ]] && roots+=("$LEGACY_DEVICES")
  local found=0
  for root in "${roots[@]}"; do
    for d in "$root"/*/; do
      d=${d%/}; [[ -d $d ]] || continue
      [[ -e $d/Disk.img ]] || continue
      [[ -n $name && $(basename "$d") != "$name" ]] && continue
      found=1
      local fw
      fw=$(basename "$(find "$d" -maxdepth 1 -type d -name '*_*_*_Restore' -print -quit 2>/dev/null || true)")
      if [[ -n $fw ]]; then
        dev=${fw%%_*}; local rest=${fw#*_}; ios=${rest%%_*}
      fi
      dev=${dev:-$(cat "$d/.iosvm-device" 2>/dev/null || true)}
      ios=${ios:-$(cat "$d/.iosvm-ios" 2>/dev/null || true)}
      [[ -n $dev ]] || dev=$(awk -F'[<>]' '/<key>device<\/key>/{getline;print $3}' "$d/config.plist" 2>/dev/null || true)
      [[ -n $dev ]] || dev=$(python3 - "$d/config.plist" <<'PY' 2>/dev/null || true
import plistlib, sys
try:
    p = plistlib.load(open(sys.argv[1], 'rb'))
    print(p.get('device', p.get('Device', '')))
except Exception:
    pass
PY
)
      if pid=$(vm_running "$d"); then state="运行中 (pid $pid)"; else state="已停止"; fi
      [[ -e $d/Disk.qcow2 ]] && state="$state · 有快照"
      printf '  %-34s %-12s %-10s %-18s %s\n' "$(basename "$d")" "${dev:-?}" "${ios:-?}" "$(du -sh "$d" 2>/dev/null | awk '{print $1}')" "$state"
      [[ -n $name ]] && info "路径：$d"
    done
  done
  (( found )) || info "没有 VM。造一台：$SELF image"
}

cmd_list() {
  echo "【已验证配对】"
  print_pairings || true
  echo
  echo "【本机 VM】"
  cmd_status
  echo
  echo "【缓存镜像】"
  find "$CACHE" -maxdepth 1 \( -name '*.ipsw' -o -name 'AppleParavirtGPU*' \) -printf '  %f  %s\n' 2>/dev/null | \
    awk '{ cmd="numfmt --to=iec " $2; cmd | getline s; close(cmd); printf "  %-56s %s\n", $1, s }'
  echo
  echo "【编译产物】"
  artifacts && info "齐全" || true
}

# ------------------------------------------------------------ snapshot 2.0 --
snap_tag_ok() { [[ $1 =~ ^[A-Za-z0-9_.-]{1,63}$ ]] || die "快照名只能用字母数字 _ . -（<=63）" 2; }

snap_list() { # dir
  local d=$1
  [[ -e $d/Disk.qcow2 ]] || { info "（无快照：还没有 Disk.qcow2 覆盖层）"; return 0; }
  qemu-img snapshot -l "$d/Disk.qcow2" | sed 's/^/  /'
}

snap_create() { # dir tag
  local d=$1 tag=$2
  [[ -e $d/Disk.qcow2 ]] || snapshot_save "$(basename "$d")" >/dev/null
  if qemu-img snapshot -l "$d/Disk.qcow2" | awk 'NR>2 {print $2}' | grep -qx "$tag"; then
    say "快照 $tag 已存在，先删除旧快照"
    qemu-img snapshot -d "$tag" "$d/Disk.qcow2"
  fi
  qemu-img snapshot -c "$tag" "$d/Disk.qcow2"
  say "已保存快照：$tag（$d/Disk.qcow2）"
}

cmd_snapshot() {
  local sub=${1:-list} name='' tag='' ; shift || true
  case $sub in
    init|save|restore|list|status|reset)
      name=${1:-}; shift || true ;;
    -h|--help) usage; return 0 ;;
    *) # 兼容旧用法： snapshot save|reset|status <名字>
      name=$sub; sub=list ;;
  esac
  case $sub in
    init)
      name=${name:-$(basename "$(vm_dir "${name:-}")" 2>/dev/null || true)}
      [[ -n $name ]] || die "用法：$SELF snapshot init <名字>" 2
      local d; d=$(need_vm "$name"); need_stopped "$d"
      snapshot_save "$name"
      ;;
    save)
      [[ -n $name ]] || die "用法：$SELF snapshot save <名字> <标签>" 2
      tag=${1:-}; [[ -n $tag ]] || die "给快照起个名字：$SELF snapshot save $name <标签>" 2
      snap_tag_ok "$tag"
      local d; d=$(need_vm "$name"); need_stopped "$d"
      snap_create "$d" "$tag"
      ;;
    restore)
      [[ -n $name && -n ${1:-} ]] || die "用法：$SELF snapshot restore <名字> <标签>" 2
      tag=$1
      local d; d=$(need_vm "$name"); need_stopped "$d"
      [[ -e $d/Disk.qcow2 ]] || die "没有快照层：$d" 3
      qemu-img snapshot -l "$d/Disk.qcow2" | awk 'NR>2 {print $2}' | grep -qx "$tag" || die "没有快照 $tag（list 看现有）" 3
      qemu-img snapshot -a "$tag" "$d/Disk.qcow2"
      say "已回滚到快照：$tag"
      ;;
    reset)
      [[ -n $name ]] || die "用法：$SELF snapshot reset <名字>" 2
      snapshot_reset "$name"
      ;;
    list|status)
      if [[ -n $name ]]; then local d; d=$(need_vm "$name"); snap_list "$d"
      else
        local root dd
        for root in "$VMS" "$LEGACY_DEVICES"; do
          [[ -d $root ]] || continue
          for dd in "$root"/*/; do
            dd=${dd%/}; [[ -e $dd/Disk.qcow2 ]] || continue
            echo "【$(basename "$dd")】"; snap_list "$dd"
          done
        done
      fi
      ;;
  esac
}

# ---------------------------------------------------------------- clone ---
META_FILES=(config.plist nvram.bin OpenAVB.bin OpenSEP.bin ecid gfx-res gfx-res.bin SEPStorage
            serial.txt .create-state .iosvm-device .iosvm-ios FirmwareOriginals)

clone_one() { # src dst [force]
  local src=$1 dst=$2 force=${3:-0}
  local sd dd
  sd=$(need_vm "$src")
  [[ -e $sd/Disk.img ]] || die "源 VM 缺 Disk.img：$sd" 3
  need_stopped "$sd"
  dd=$VMS/$dst
  [[ -e $dd ]] && { (( force )) || die "目标已存在：$dd（加 --force 覆盖）" 1; rm -rf -- "$dd"; }
  [[ $sd == "$dd" ]] && die "源与目标相同" 2
  need_gb "$VMS" 1 "clone 只写几十 MB 覆盖层"
  mkdir -p "$dd"
  local f
  for f in "${META_FILES[@]}"; do [[ -e $sd/$f ]] && cp -a "$sd/$f" "$dd/$f"; done
  [[ -d $sd/backup ]] && cp -a "$sd/backup" "$dd/backup"
  qemu-img create -q -f qcow2 -F raw -b "$sd/Disk.img" "$dd/Disk.qcow2"
  chmod 444 "$sd/Disk.img"
  printf '%s\n' "$(date -Is)" > "$dd/.snapshot-created"
  printf '%s\n' "$(free_cid)" > "$dd/cid"
  cp -a "$sd/.iosvm-device" "$dd/.iosvm-device" 2>/dev/null || true
  [[ -e $sd/.iosvm-ios ]] && cp -a "$sd/.iosvm-ios" "$dd/.iosvm-ios"
  say "克隆完成：$dst ← $src"
  info "磁盘是共享只读层（$sd/Disk.img），写入落在 $dd/Disk.qcow2"
  info "CID：$(cat "$dd/cid")"
  info "开机：$SELF start $dst   （源与克隆别同时开机：会抢 VSOCK CID）"
}

cmd_clone() {
  local force=0
  local -a pos=()
  while [[ $# -gt 0 ]]; do
    case $1 in
      --force|-f) force=1 ;;
      -h|--help) usage; exit 0 ;;
      -*) die "clone: 未知参数 $1" ;;
      *) pos+=("$1") ;;
    esac; shift
  done
  ((${#pos[@]} == 2)) || die "用法：$SELF clone <源> <新名> [--force]" 2
  clone_one "${pos[0]}" "${pos[1]}" "$force"
}

# ------------------------------------------------------------ start/stop ---
cmd_stop() {
  local name=${1:-}; [[ -n $name ]] || die "用法：$SELF stop <名字>" 2
  local d; d=$(need_vm "$name")
  run_stop "$name"
}

cmd_start() {
  local name='' accel='' audio=0 mic=0
  while [[ $# -gt 0 ]]; do
    case $1 in
      --accel) accel=$2; shift ;;
      --audio) audio=1 ;;
      --mic) mic=1 ;;
      -h|--help) usage; exit 0 ;;
      -*) die "start: 未知参数 $1（Phase 1.5 支持：--accel）" 2 ;;
      *) name=$1 ;;
    esac; shift
  done
  [[ -n $name ]] || die "用法：$SELF start <名字> [--accel tcg|xlt] [--audio] [--mic]" 2
  local d; d=$(need_vm "$name")
  accel=${accel:-$DEFAULT_ACCEL}
  case $accel in
    tcg) ;;
    xlt) die "xlt 加速在 Phase 5 接入（当前只支持 tcg）；见后续文档 G5" 3 ;;
    *) die "未知 accel：$accel（可选 tcg|xlt）" 2 ;;
  esac
  (( audio )) && die "音频在 Phase 2 接入（当前 start --audio 未实现）" 3
  (( mic )) && die "麦克风在 Phase 2 接入（当前 start --mic 未实现）" 3
  if vm_running "$d" >/dev/null; then warn "VM 已在运行：$name"; return 0; fi
  run_start "$name"
  guest_wait_health "$d" 180 >/dev/null && info "vphoned 就绪" || warn "vphoned 未在 180s 内应答（串口日志：$LOGS/start-$name.log）"
}
