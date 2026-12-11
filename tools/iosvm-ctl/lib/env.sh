# shellcheck shell=bash
# lib/env.sh —— 主机环境体检 / 编译编排
# ---------------------------------------------------------------- build ----
deps_ok() {
  local p v ok=1
  for p in libplist-2.0 libimobiledevice-1.0 libimobiledevice-glue-1.0 libusbmuxd-2.0; do
    v=$(pkg-config --modversion "$p" 2>/dev/null || true)
    [[ -n $v ]] || { warn "缺 $p"; ok=0; continue; }
  done
  pkg-config --exists libtatsu 2>/dev/null || [[ -e /usr/local/lib/libtatsu.so ]] || { warn "缺 libtatsu"; ok=0; }
  (( ok ))
}

artifacts() { # 打印缺失的产物
  local miss=0
  [[ -x $SRC/qemu/build/qemu-system-aarch64 ]] || { info "缺 QEMU：$SRC/qemu/build/qemu-system-aarch64"; miss=1; }
  [[ -x $VC ]] || { info "缺 vphone-cli：$VC"; miss=1; }
  [[ -f $RELEASE/app/VPhone.bundle/Contents/Resources/guest-resources/vphoned ]] ||
    { info "缺 release bundle：$RELEASE/app/VPhone.bundle"; miss=1; }
  return $miss
}


cmd_build() {
  local force=0 phase=all
  while [[ $# -gt 0 ]]; do
    case $1 in
      --force|-f) force=1 ;;
      --phase) phase=$2; shift ;;
      deps|sources|build|release) phase=$1 ;;
      -h|--help) usage; exit 0 ;;
      *) die "build: 未知参数 $1" ;;
    esac; shift
  done
  [[ -f $SRC/setup/setup.sh ]] || die "找不到 $SRC/setup/setup.sh（设 IOSVM_SRC）"
  ensure_dirs
  export VSETUP_CACHE=$CACHE VSETUP_DEVICES=$VMS VSETUP_RELEASE=$RELEASE

  if (( ! force )) && artifacts >/dev/null 2>&1; then
    say "编译产物齐全，跳过（--force 可强制重编）"
    artifacts || true
    return 0
  fi
  artifacts || true

  if [[ $phase == all || $phase == deps ]]; then
    say "依赖库"
    if deps_ok; then info "libplist/glue/usbmuxd/imobiledevice/libtatsu 已满足"
    else
      warn "Ubuntu 24.04 官方不支持，需要 /usr/local 新库；尝试安装基础包"
      sudo apt-get update -qq && sudo apt-get install -y --no-install-recommends \
        libplist-dev libusbmuxd-dev libimobiledevice-dev libimobiledevice-glue-dev || true
      deps_ok || die "移动端库仍不满足，请看 $IOSVM_HOME/logs/build-*.log（P1 文档的补库步骤尚未自动化）"
    fi
  fi

  if [[ $phase == all || $phase == sources ]]; then
    say "源码/子模块"
    if [[ -d $SRC/qemu && -d $SRC/reims-vgpu && -f $SRC/setup/setup.sh ]]; then
      info "源码树已存在（本机 gitlink 曾断链；刷新失败不致命，直接编）"
      git -C "$SRC" submodule update --init 2>&1 | tee -a "$LOGS/build-sources.log" || \
        warn "子模块刷新失败，继续用现有源码"
      git -C "$SRC" submodule update --init util/mlib 2>&1 | tee -a "$LOGS/build-sources.log" || true
    else
      "$SRC/setup/setup.sh" sources -y 2>&1 | tee -a "$LOGS/build-sources.log"
    fi
  fi

  if [[ $phase == all || $phase == build ]]; then
    say "编译（reims-vgpu → QEMU → vphone-cli → usbmuxd → apfs）"
    say "日志：$LOGS/build-$(date +%Y%m%d-%H%M%S).log（耗时可观，慢慢等）"
    "$SRC/setup/setup.sh" build -y 2>&1 | tee -a "$LOGS/build-$(date +%Y%m%d-%H%M%S).log"
  fi

  if [[ $phase == all || $phase == release ]]; then
    say "release 包（VPhone.bundle）"
    "$SRC/setup/setup.sh" release -y 2>&1 | tee -a "$LOGS/build-release.log"
  fi

  if [[ $phase == all || $phase == build || $phase == release ]]; then
    artifacts && { say "编译完成"; info "QEMU：$SRC/qemu/build/qemu-system-aarch64"; info "vphone-cli：$VC"; info "release：$RELEASE"; } ||
      die "编译后仍有产物缺失（见上面清单）"
  else
    say "阶段 $phase 完成"
  fi
}


cmd_doctor() {
  local bad=0 warnc=0
  ensure_dirs
  echo "主机"
  info "系统：$(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-?}")  内核：$(uname -r)  架构：$(uname -m)"
  info "CPU：$(nproc) 核   内存：$(free -g | awk 'NR==2 {print $2"G（可用 "$7"G）"}')"
  local gb; gb=$(free_gb "$VMS"); info "VM 目录：$VMS（剩 ${gb}G；造一台约 60G）"
  (( gb >= 45 )) || { warn "VM 目录空间偏少"; warnc=$((warnc+1)); }
  gb=$(free_gb "$CACHE"); info "缓存目录：$CACHE（剩 ${gb}G）"
  (( gb >= 15 )) || { warn "缓存空间偏少（一个 IPSW 最大约 12G）"; warnc=$((warnc+1)); }
  [[ $(free -g | awk 'NR==2 {print $7}') -ge 10 ]] || { warn "可用内存 <10G，8G VM 可能不稳"; warnc=$((warnc+1)); }
  for c in curl git python3 qemu-img 7z; do have "$c" || { warn "缺命令：$c"; warnc=$((warnc+1)); }; done
  [[ -e /dev/kvm ]] && info "KVM：有（x86 宿主不用；Apple Silicon 宿主可用）" || dim "  KVM：无（TCG 软件模拟，正常）"
  [[ -e /dev/vhost-vsock ]] && info "vhost-vsock：有" || { warn "无 /dev/vhost-vsock（VM 会退回 VSOCK=uds，能跑）"; warnc=$((warnc+1)); }
  info "vm.max_map_count：$(cat /proc/sys/vm/max_map_count 2>/dev/null)"
  echo
  echo "源码 / 产物"
  [[ -d $SRC ]] && info "源码：$SRC" || { warn "缺源码树：$SRC"; bad=1; }
  [[ -f $SRC/setup/create-vm.sh ]] || { warn "缺 $SRC/setup/create-vm.sh"; bad=1; }
  artifacts && info "编译产物：齐全" || warnc=$((warnc+1))
  if deps_ok; then info "移动端库：齐全"; else warn "移动端库不全（Ubuntu 24.04 需 /usr/local 新库）"; warnc=$((warnc+1)); fi
  echo
  echo "镜像缓存"
  local n; n=$(find "$CACHE" -maxdepth 1 -name '*.ipsw' 2>/dev/null | wc -l)
  info "IPSW 文件：$n 个"
  find "$CACHE" -maxdepth 1 -name '*.ipsw' -printf '  %f\n' 2>/dev/null | sed 's/^/  /'
  echo
  (( bad )) && { printf '%s结论：有硬阻塞%s\n' "$C_R" "$C_0"; return 1; }
  (( warnc )) && printf '%s结论：可跑，有 %d 条提醒%s\n' "$C_Y" "$warnc" "$C_0" || printf '%s结论：全绿%s\n' "$C_B" "$C_0"
}

