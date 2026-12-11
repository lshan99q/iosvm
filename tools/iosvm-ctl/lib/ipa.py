#!/usr/bin/env python3
"""ipa.py —— 宿主机侧 IPA 检查（不依赖客机）

  ipa.py inspect FILE   输出 JSON：bundle_id / executable / cryptid / arch / size
  ipa.py verify  FILE   校验未加密（cryptid==0），加密则退出码 4

cryptid 来自 Mach-O load command LC_ENCRYPTION_INFO(_64)；App Store 包常为 1（FairPlay），
此类 IPA 只能在已越狱 + 装 FairPlay 转储工具的环境里处理，vphoned 的 appinst 会失败。
"""
import json
import os
import plistlib
import struct
import sys
import zipfile

LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2C
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF


def macho_cryptid(data):
    if len(data) < 32:
        return None
    magic = struct.unpack("<I", data[:4])[0]
    if magic in (FAT_MAGIC, FAT_MAGIC_64):
        nfat = struct.unpack(">I", data[4:8])[0]
        for i in range(nfat):
            base = 8 + i * (32 if magic == FAT_MAGIC_64 else 20)
            if magic == FAT_MAGIC:
                _, _, off, size, _align = struct.unpack(">IIIII", data[base:base + 20])
            else:
                _, _, off, size, _align, _res = struct.unpack(">IIQQII", data[base:base + 32])
            sub = macho_cryptid(data[off:off + size])
            if sub is not None:
                return sub
        return None
    if magic != MH_MAGIC_64:  # 非 64 位或大端，直接认作未知
        return None
    ncmds = struct.unpack("<I", data[16:20])[0]
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack("<II", data[off:off + 8])
        if cmdsize < 8:
            break
        if cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64):
            if off + 20 > len(data):
                return None
            cryptid = struct.unpack("<I", data[off + 16:off + 20])[0]
            return cryptid
        off += cmdsize
    return None


def inspect(path):
    out = {"path": path, "size": os.path.getsize(path), "ok": False}
    with zipfile.ZipFile(path) as z:
        apps = set()
        for n in z.namelist():
            if not n.startswith("Payload/"):
                continue
            i = n.find(".app/")
            if i > 0:
                apps.add(n[: i + 4])
        if not apps:
            raise SystemExit("IPA 里没有 Payload/*.app/")
        appdir = sorted(apps, key=lambda s: s.count("/"))[0]
        infos = [n for n in z.namelist() if n == appdir + "/Info.plist"]
        if not infos:
            raise SystemExit("找不到 %s/Info.plist" % appdir)
        info = plistlib.loads(z.read(infos[0]))
        out["bundle_id"] = info.get("CFBundleIdentifier")
        exe = info.get("CFBundleExecutable")
        out["executable"] = exe
        binpath = appdir + "/" + exe
        if binpath not in z.namelist():
            raise SystemExit("找不到可执行文件 %s" % binpath)
        cryptid = macho_cryptid(z.read(binpath))
        if cryptid is None:
            raise SystemExit("%s 不是可解析的 64 位 Mach-O（或文件被剥离）" % binpath)
        out["cryptid"] = cryptid
        out["encrypted"] = cryptid != 0
        out["_appdir"] = appdir
        out["ok"] = not out["encrypted"]
        out["signing"] = "encrypted(FairPlay)" if out["encrypted"] else "not-encrypted"
    return out


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("inspect", "verify"):
        print(__doc__)
        return 2
    try:
        r = inspect(sys.argv[2])
    except SystemExit as e:
        print(json.dumps({"ok": False, "error": str(e)}, ensure_ascii=False))
        return 4
    except Exception as e:  # noqa: BLE001
        print(json.dumps({"ok": False, "error": "%s: %s" % (type(e).__name__, e)}, ensure_ascii=False))
        return 1
    r.pop("_appdir", None)
    print(json.dumps(r, ensure_ascii=False))
    return 0 if r["ok"] else 4


if __name__ == "__main__":
    sys.exit(main())
