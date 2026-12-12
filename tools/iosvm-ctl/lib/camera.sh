# shellcheck shell=bash
# lib/camera.sh —— Phase 3 预留：摄像头透传/回灌（未实现，退出码 3）
cmd_camera() {
  case ${1:-status} in
    status|on|off) die "摄像头链路在 Phase 3 接入（camera on/off/status 未实现）" 3 ;;
    -h|--help) usage; exit 0 ;;
    *) die "camera: 未知参数 $1" 2 ;;
  esac
}
