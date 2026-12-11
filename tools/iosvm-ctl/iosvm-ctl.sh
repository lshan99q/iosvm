#!/usr/bin/env bash
# iosvm-ctl —— IOSVM 一键镜像制作器 / 虚拟机工具（Phase 1.5）
#
# 一条命令：下载想要的 iOS 镜像（IPSW）→ 编译 vphone-Linux 四件套（按需）→
# 制作启动 iOS 虚拟机所需的系统文件（VM bundle）→ 起停 / 快照 / 克隆 / 装 App / 越狱引导。
#
#   iosvm-ctl image                 # 交互式：选机型/版本 → 全流程 → 问你要不要开机
#   iosvm-ctl image --device iPhone17,3 --ios 26.6.2 --name myphone --yes --start
#   iosvm-ctl doctor                # 体检主机与已有产物
#   iosvm-ctl build [--force]       # 编译（缺什么编什么，已编好则跳过）
#   iosvm-ctl fetch --device … --ios …
#   iosvm-ctl create <名字> --device … --ios …
#   iosvm-ctl start|stop|status|list [名字]
#   iosvm-ctl snapshot init|save TAG|restore TAG|list [名字]
#   iosvm-ctl clone <源> <新名> [--force]
#   iosvm-ctl bootstrap-jb <名字> [--layout rootless|roothide] [--auto-snap [TAG]]
#   iosvm-ctl install <名字> <app.ipa>… [--launch]
#   iosvm-ctl install-deb <名字> <x.deb>… [--respring]
#   iosvm-ctl apps <名字> | uninstall <名字> <bundle-id> [--yes]
#   iosvm-ctl net-check <名字> | net-proxy <名字> <http://10.0.2.2:8080|off> | net-fix <名字> [--dns IP]
#   iosvm-ctl camera|audio-check|apns-import|fairplay-install|bench   （Phase 2–5 预留）
#
# 环境变量见 lib/common.sh（IOSVM_HOME / IOSVM_DNS / IOSVM_PROXY / IOSVM_DEFAULT_ACCEL）。
# 配置：~/.config/iosvm/config.env
set -Eeuo pipefail

SELF=$(readlink -f "${BASH_SOURCE[0]}")
SELF_DIR=$(cd "$(dirname "$SELF")" && pwd)
LIB=${IOSVM_LIB:-$SELF_DIR/lib}
export SELF LIB

# shellcheck source=lib/common.sh
source "$LIB/common.sh"
# shellcheck source=lib/env.sh
source "$LIB/env.sh"
# shellcheck source=lib/firmware.sh
source "$LIB/firmware.sh"
# shellcheck source=lib/vm.sh
source "$LIB/vm.sh"
# shellcheck source=lib/network.sh
source "$LIB/network.sh"
# shellcheck source=lib/jb.sh
source "$LIB/jb.sh"
# shellcheck source=lib/pkg.sh
source "$LIB/pkg.sh"
for m in audio camera appleid bench; do
  # shellcheck source=lib/$m.sh
  source "$LIB/$m.sh"
done

usage() {
  cat <<USAGE
iosvm-ctl —— IOSVM 一键镜像制作器 / 虚拟机工具（v$(cat "$SELF_DIR/VERSION" 2>/dev/null || echo 1.5.0)）

【造机】
  image  [--device D --ios V --name N] [--yes] [--start|--no-start] [--no-snapshot]
                            一键：下载镜像 → 编译 → 造系统文件 → 问是否开机
  fetch   --device D --ios V [--cloudos TAG] [--retries N] [--dry-run]
  create  <名字> --device D --ios V [--scale N] [--start|--no-start] [--no-snapshot]
  build   [--force]          编译 host / guest / xlt / QEMU（缺什么编什么）
  artifacts                  只看缺哪些产物
  deps-build                 源码编译移动端库到 /usr/local（Ubuntu 24.04 缺 libtatsu/1.4）
  doctor                     体检主机依赖、磁盘与编译产物

【虚拟机】
  start <名字> [--accel tcg|xlt] [--audio] [--mic]
  stop <名字>
  status [名字]              列出/查看 VM
  list                       已验证配对 + 本机 VM + 缓存 + 产物
  snapshot init <名字>       首次建只读 Disk.img + qcow2 覆盖层
  snapshot save <名字> <标签>  给 qcow2 打快照
  snapshot restore <名字> <标签>  回滚到快照
  snapshot list [名字]       列快照
  clone <源> <新名> [--force] 共享只读磁盘克隆（零拷贝，几十 MB）

【越狱 / 装包（Phase 1.5）】
  bootstrap-jb <名字> [--layout rootless|roothide] [--auto-snap [标签]] [--no-ui]
  install <名字> <app.ipa>… [--launch]      校验 cryptid → 上传 → appinst → 可选启动
  install-deb <名字> <x.deb>… [--respring]  需已 bootstrap（dpkg -i，失败自动 apt -f）
  apps <名字>                                列已安装应用
  uninstall <名字> <bundle-id> [--yes]

【网络】
  net-check <名字>             L1-L5 分层体检
  net-proxy <名字> <http://10.0.2.2:8080|off>
  net-fix <名字> [--dns IP]    修客机 DNS

【预留（Phase 2–5，当前退出码 3）】
  camera on|off|status   audio-check   apns-import   fairplay-install   bench

退出码：0 成功 / 1 运行错误 / 2 参数错误 / 3 环境缺失
USAGE
}

main() {
  local cmd=${1:-}
  [[ $# -gt 0 ]] && shift || true
  case $cmd in
    ''|-h|--help|help) usage; exit 0 ;;
    version|--version) cat "$SELF_DIR/VERSION" 2>/dev/null || echo 1.5.0 ;;
    doctor) cmd_doctor "$@" ;;
    deps-build|deps) deps_build "$@" ;;
    build) cmd_build "$@" ;;
    artifacts) artifacts && say "产物齐全" || exit 1 ;;
    fetch) cmd_fetch "$@" ;;
    create) cmd_create "$@" ;;
    image|oneclick) cmd_image "$@" ;;
    status) cmd_status "$@" ;;
    list|ls) cmd_list "$@" ;;
    start) cmd_start "$@" ;;
    stop) cmd_stop "$@" ;;
    snapshot) cmd_snapshot "$@" ;;
    clone) cmd_clone "$@" ;;
    bootstrap-jb|jb) cmd_bootstrap_jb "$@" ;;
    install) cmd_install "$@" ;;
    install-deb|installdeb) cmd_install_deb "$@" ;;
    apps) cmd_apps "$@" ;;
    uninstall) cmd_uninstall "$@" ;;
    net-check) cmd_net_check "$@" ;;
    net-fix) cmd_net_fix "$@" ;;
    net-proxy) cmd_net_proxy "$@" ;;
    camera) cmd_camera "$@" ;;
    audio-check) cmd_audio_check "$@" ;;
    apns-import) cmd_apns_import "$@" ;;
    fairplay-install) cmd_fairplay_install "$@" ;;
    bench) cmd_bench "$@" ;;
    *) die "未知命令：$cmd（iosvm-ctl --help）" 2 ;;
  esac
}

main "$@"
