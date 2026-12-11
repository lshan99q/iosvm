#!/usr/bin/env python3
"""guest.py —— 主机侧 vphoned 客户端（VSOCK / UNIX socket 双通道）

子命令：
  rpc       --vm DIR METHOD [JSON]              调任意方法，原样打印响应
  eval      --vm DIR --source JS [--timeout MS] script.eval
  put       --vm DIR LOCAL REMOTE               上传文件
  health    --vm DIR                            一次健康检查
  wait-health --vm DIR [--timeout S]            轮询直到 vphoned 可用
  prefs     --vm DIR get|proxy-host|set-proxy   读/改客机网络偏好（备用）

约定：VM 目录下 cid 文件给出 VSOCK CID，缺省 3；也可用环境变量 IOSVM_CID 覆盖。
"""
import argparse
import base64
import json
import os
import socket
import sys
import time

DEFAULT_CID = 3
DEFAULT_PORT = 1339
SOCK_ENV = "IOSVM_VSOCK_SOCK"


def cid_of(vm):
    if os.environ.get("IOSVM_CID"):
        return int(os.environ["IOSVM_CID"])
    p = os.path.join(vm, "cid")
    if os.path.exists(p):
        with open(p) as f:
            t = f.read().strip()
        if t.isdigit():
            return int(t)
    return DEFAULT_CID


def _conn(cid, sock_path):
    if sock_path and os.path.exists(sock_path):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(120)
        s.connect(sock_path)
        return s
    s = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
    for opt in ("SO_VM_SOCKETS_BUFFER_MAX_SIZE", "SO_VM_SOCKETS_BUFFER_SIZE"):
        if hasattr(socket, opt):
            s.setsockopt(socket.AF_VSOCK, getattr(socket, opt), 4 << 20)
    s.settimeout(120)
    s.connect((cid, DEFAULT_PORT))
    return s


def _read_http(s):
    data = b""
    while True:
        c = s.recv(1 << 20)
        if not c:
            break
        data += c
    head, _, body = data.partition(b"\r\n\r\n")
    line = head.split(b"\r\n", 1)[0]
    try:
        status = int(line.split(b" ")[1])
    except Exception:
        raise RuntimeError("vphoned 响应异常：%r" % data[:200])
    return status, body


def request(vm, method, params=None, timeout=120):
    cid = cid_of(vm)
    sock_path = os.environ.get(SOCK_ENV) or "/tmp/vphone.sock"
    body = json.dumps({"method": method, "params": params or {}, "id": 1}).encode()
    req = (
        b"POST /v1/rpc HTTP/1.1\r\nHost: localhost\r\n"
        b"Content-Type: application/json\r\nConnection: close\r\n"
        b"Content-Length: %d\r\n\r\n" % len(body)
    ) + body
    last = None
    for attempt in range(2):
        try:
            s = _conn(cid, sock_path if attempt == 0 else None)
            s.sendall(req)
            status, resp = _read_http(s)
            s.close()
            if status != 200:
                raise RuntimeError("vphoned HTTP %d: %s" % (status, resp[:300].decode(errors="replace")))
            return json.loads(resp)
        except (ConnectionRefusedError, FileNotFoundError, socket.timeout) as e:
            last = e
            time.sleep(1)
    raise RuntimeError("连接 vphoned 失败（CID %s / %s）：%s" % (cid, sock_path, last))


def put_file(vm, local, remote):
    with open(local, "rb") as f:
        payload = f.read()
    cid = cid_of(vm)
    sock_path = os.environ.get(SOCK_ENV) or "/tmp/vphone.sock"
    req = (
        b"PUT /v1/files/content?path=" + _urlquote(remote) + b" HTTP/1.1\r\nHost: localhost\r\n"
        b"Content-Type: application/octet-stream\r\nConnection: close\r\n"
        b"Content-Length: %d\r\n\r\n" % len(payload)
    ) + payload
    s = _conn(cid, sock_path)
    s.sendall(req)
    status, resp = _read_http(s)
    s.close()
    if status not in (200, 201, 204):
        raise RuntimeError("上传失败 HTTP %d: %s" % (status, resp[:300].decode(errors="replace")))
    return status


def _urlquote(s):
    from urllib.parse import quote

    return quote(s, safe="/").encode()


def health(vm):
    return request(vm, "device.info", {}, timeout=10)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vm", required=True)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("rpc")
    p.add_argument("method")
    p.add_argument("params", nargs="?", default="{}")

    p = sub.add_parser("eval")
    p.add_argument("--source", help="JS 源码或 @文件")
    p.add_argument("--timeout", type=int, default=30000)

    p = sub.add_parser("put")
    p.add_argument("local")
    p.add_argument("remote")

    sub.add_parser("health")

    p = sub.add_parser("wait-health")
    p.add_argument("--timeout", type=int, default=120)

    p = sub.add_parser("prefs")
    p.add_argument("op", choices=["get", "backup", "set-proxy"])

    a = ap.parse_args()
    try:
        if a.cmd in ("rpc",):
            out = request(a.vm, a.method, json.loads(a.params))
            print(json.dumps(out, ensure_ascii=False))
        elif a.cmd == "eval":
            src = a.source
            if src.startswith("@"):
                with open(src[1:]) as f:
                    src = f.read()
            out = request(a.vm, "script.eval", {"source": src, "timeout_ms": a.timeout})
            r = out.get("result", out)
            if isinstance(r, dict) and r.get("ok") is False:
                print(json.dumps(r, ensure_ascii=False))
                sys.exit(1)
            print(json.dumps(out, ensure_ascii=False))
        elif a.cmd == "put":
            put_file(a.vm, a.local, a.remote)
            print(json.dumps({"ok": True, "path": a.remote}))
        elif a.cmd == "health":
            r = request(a.vm, "script.info", {})
            ok = bool(r.get("result", {}).get("available"))
            print(json.dumps({"ok": ok, "detail": r.get("result")}, ensure_ascii=False))
            sys.exit(0 if ok else 1)
        elif a.cmd == "wait-health":
            deadline = time.time() + a.timeout
            while time.time() < deadline:
                try:
                    r = request(a.vm, "script.info", {})
                    if r.get("result", {}).get("available"):
                        print(json.dumps(r.get("result"), ensure_ascii=False))
                        return
                except Exception:
                    pass
                time.sleep(2)
            print(json.dumps({"ok": False, "error": "vphoned 在 %ss 内未就绪" % a.timeout}))
            sys.exit(1)
        elif a.cmd == "prefs":
            sys.exit(prefs(a))
    except Exception as e:  # noqa: BLE001
        print(json.dumps({"ok": False, "error": str(e)}, ensure_ascii=False))
        sys.exit(1)


PREF_PATH = "/var/preferences/SystemConfiguration/preferences.plist"


def _read_prefs(vm):
    """files.plist 返回解析后的 JSON；备份用 files.read(base64) 保留原字节。"""
    r = request(vm, "files.plist", {"path": PREF_PATH})
    return r.get("result", {}).get("plist") or r.get("result")


def prefs(a):
    vm = a.vm
    if a.op == "get":
        print(json.dumps(_read_prefs(vm), ensure_ascii=False, indent=1))
        return 0
    if a.op == "backup":
        import shutil

        dst_dir = os.path.join(vm, "backup")
        os.makedirs(dst_dir, exist_ok=True)
        dst = os.path.join(dst_dir, "preferences.plist.%s" % time.strftime("%Y%m%d-%H%M%S"))
        r = request(vm, "files.read", {"path": PREF_PATH})
        plist = r.get("result", {}).get("plist")
        data = None
        if isinstance(plist, dict) and plist.get("base64"):
            data = base64.b64decode(plist["base64"])
        if data is None:
            raise RuntimeError("files.read 未返回 base64：%s" % json.dumps(r)[:300])
        with open(dst, "wb") as f:
            f.write(data)
        print(json.dumps({"ok": True, "backup": dst, "bytes": len(data)}))
        return 0
    if a.op == "set-proxy":
        print(json.dumps({"ok": False, "error": "set-proxy 由 net-proxy 子命令实现（host 侧 plist 改写）"}))
        return 2
    return 2


if __name__ == "__main__":
    main()
