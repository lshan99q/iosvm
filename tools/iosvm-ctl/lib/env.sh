# shellcheck shell=bash
# lib/env.sh —— 主机环境体检 / 编译编排
# ---------------------------------------------------------------- build ----
# ---- 移动端库：Ubuntu 24.04 及更老发行版不能靠 apt（缺 libtatsu / 1.4 版 libimobiledevice）----
# 版本钉死，与 vphone-cli 1.4 恢复链匹配：
#   libplist 2.8.1 / libimobiledevice-glue 1.3.3 / libusbmuxd 2.1.1 / libtatsu 1.1.1 / libimobiledevice 1.4.0
DEPS_PREFIX=${IOSVM_DEPS_PREFIX:-/usr/local}
DEPS_SRC=${IOSVM_DEPS_SRC:-$TMP/deps}

deps_ok() {
  local p v ok=1 pc="${PKG_CONFIG_PATH:-}"
  [[ -d $DEPS_PREFIX/lib/pkgconfig ]] && pc="$DEPS_PREFIX/lib/pkgconfig${pc:+:$pc}"
  for p in libplist-2.0 libimobiledevice-1.0 libimobiledevice-glue-1.0 libusbmuxd-2.0 libtatsu-1.0; do
    v=$(PKG_CONFIG_PATH=$pc pkg-config --modversion "$p" 2>/dev/null || true)
    [[ -n $v ]] || { warn "缺 $p"; ok=0; continue; }
  done
  PKG_CONFIG_PATH=$pc pkg-config --exists libtatsu-1.0 2>/dev/null ||
    [[ -e $DEPS_PREFIX/lib/libtatsu.so || -e /usr/local/lib/libtatsu.so ]] ||
    { warn "缺 libtatsu"; ok=0; }
  (( ok ))
}

_deps_sudo() { # 需要 root 写 /usr/local；优先免密 sudo，其次交互 sudo
  if sudo -n true 2>/dev/null; then sudo -n "$@"
  elif tty_ok; then sudo "$@"
  else die "需要 sudo 权限安装到 $DEPS_PREFIX（或改 IOSVM_DEPS_PREFIX 到可写目录）" 3
  fi
}

_deps_apt_basics() {
  have apt-get || return 0
  say "安装编译基础包（autoconf/automake/libtool/libusb/openssl/curl…）"
  sudo -n apt-get update -qq >/dev/null 2>&1 || true
  sudo -n apt-get install -y --no-install-recommends \
    autoconf automake libtool pkg-config make git curl ca-certificates \
    libusb-1.0-0-dev libssl-dev libcurl4-openssl-dev libbz2-dev libzip-dev \
    libreadline-dev zlib1g-dev >/dev/null 2>&1 || {
      warn "apt 安装基础包失败（可能无 sudo/离线）；继续尝试用现有工具链"
      return 1; }
  return 0
}

_deps_from_tarball() { # name ver url
  local name=$1 ver=$2 url=$3 dir log
  dir=$DEPS_SRC/$name-$ver
  log=$LOGS/deps-$name.log
  if [[ ! -d $dir ]]; then
    say "下载 $name $ver"
    curl -fL --retry 3 --connect-timeout 15 -o "$dir.tar.bz2" "$url" || { warn "下载失败：$url"; return 1; }
    mkdir -p "$DEPS_SRC"
    tar -xjf "$dir.tar.bz2" -C "$DEPS_SRC" || { warn "解包失败"; return 1; }
  fi
  say "编译 $name $ver → $DEPS_PREFIX"
  (
    cd "$dir" || exit 1
    { ./configure --prefix="$DEPS_PREFIX" --without-cython && make -j"$(nproc)" && _deps_sudo make install; } >>"$log" 2>&1
  ) || { warn "$name 编译失败：$log"; return 1; }
}

_deps_from_git() { # name ver url [configure 额外参数...]
  local name=$1 ver=$2 url=$3 dir log extra
  dir=$DEPS_SRC/$name
  shift 3; extra="$*"
  log=$LOGS/deps-$name.log
  if [[ -d $dir/.git ]]; then
    git -C "$dir" fetch -q --depth 1 origin "refs/tags/$ver:refs/tags/$ver" 2>/dev/null || true
    git -C "$dir" checkout -q "$ver" 2>/dev/null || true
  else
    say "克隆 $name $ver"
    git clone -q --depth 1 --branch "$ver" "$url" "$dir" || { warn "克隆失败：$url"; return 1; }
  fi
  say "编译 $name $ver → $DEPS_PREFIX"
  (
    cd "$dir" || exit 1
    { ./autogen.sh --prefix="$DEPS_PREFIX" $extra && make -j"$(nproc)" && _deps_sudo make install; } >>"$log" 2>&1 || \
    { ./configure --prefix="$DEPS_PREFIX" $extra && make -j"$(nproc)" && _deps_sudo make install; } >>"$log" 2>&1
  ) || { warn "$name 编译失败：$log"; return 1; }
}

deps_build() {
  ensure_dirs
  if deps_ok; then
    say "移动端库已满足（$DEPS_PREFIX），跳过"
    return 0
  fi
  mkdir -p "$DEPS_SRC"
  need_gb "$TMP" 2 "源码补库"
  _deps_apt_basics || true
  _deps_sudo true            # 预先取 sudo 凭据，避免 make install 时在非交互环境卡住
  _deps_from_tarball libplist 2.8.1 "https://github.com/libimobiledevice/libplist/releases/download/2.8.1/libplist-2.8.1.tar.bz2" || return 1
  _deps_from_git libimobiledevice-glue 1.3.3 "https://github.com/libimobiledevice/libimobiledevice-glue.git" || return 1
  _deps_from_git libusbmuxd 2.1.1 "https://github.com/libimobiledevice/libusbmuxd.git" || return 1
  _deps_from_git libtatsu 1.1.1 "https://github.com/libimobiledevice/libtatsu.git" || return 1
  _deps_from_git libimobiledevice 1.4.0 "https://github.com/libimobiledevice/libimobiledevice.git" --without-cython || return 1
  _deps_sudo ldconfig
  ldconfig -p | grep -q libtatsu && info "ldconfig 已刷新"
  deps_ok && { say "移动端库补全完成（$DEPS_PREFIX）"; return 0; }
  warn "编译完成但 pkg-config 仍看不到；检查 PKG_CONFIG_PATH=$DEPS_PREFIX/lib/pkgconfig 与 ldconfig"
  return 1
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
    if deps_ok; then
      info "libplist/glue/usbmuxd/imobiledevice/libtatsu 已满足"
    else
      warn "移动端库不全：Ubuntu 24.04 及更老的发行版没有 libtatsu / libimobiledevice 1.4"
      _deps_apt_basics || true
      if ! deps_ok; then
        if [[ ${IOSVM_AUTO_DEPS:-} == 1 ]] || ask_yes "从源码编译 libplist/glue/usbmuxd/libtatsu/libimobiledevice 到 $DEPS_PREFIX（约 3-8 分钟）？" y; then
          deps_build || die "源码补库失败：见 $LOGS/deps-*.log" 1
        else
          die "缺移动端库；可先 $SELF deps-build，或加 IOSVM_AUTO_DEPS=1 让 build 自动补" 3
        fi
        deps_ok || die "补库后仍不满足：见 $LOGS/deps-*.log" 1
      fi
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

