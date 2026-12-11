# ---------------------------------------------------------------- create ---
vm_dir() { # name -> devices 根下的路径；先本目录，再兼容老 /data/vphone-devices
  local name=$1 d
  if [[ -d $VMS/$name ]]; then printf '%s\n' "$VMS/$name"; return 0; fi
  if [[ -d $LEGACY_DEVICES/$name ]]; then printf '%s\n' "$LEGACY_DEVICES/$name"; return 0; fi
  return 1
}

vm_running() { # path -> pid 或空
  local d=$1 p
  for p in $(pgrep -x qemu-system-aar 2>/dev/null || true); do
    tr '\0' '\n' < "/proc/$p/cmdline" 2>/dev/null | grep -q "file=$d/Disk.img" && { printf '%s\n' "$p"; return 0; }
  done
  return 1
}

snapshot_save() { # name（要求已停机）
  local name=$1 d overlay
  d=$(vm_dir "$name") || die "VM 不存在：$name"
  [[ -e $d/Disk.img ]] || die "缺 $d/Disk.img"
  if vm_running "$d" >/dev/null; then die "VM 还在跑，先 stop 再做快照"; fi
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

