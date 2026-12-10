#!/usr/bin/env python3
"""Build two immutable AArch64 images from a pinned external Buildroot tree."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from verify import verify

EXTERNAL = Path(__file__).resolve().parent
ROOT = EXTERNAL.parents[1]
VERSION = "2025.02.20"
SHA256 = "fa79fa606387b3d485a6cfd30eb2302b2cc30775ffb668f2a1269ff4c9674b6b"
CACHE = Path(os.getenv("SVCGUARD_CACHE", Path.home()/".cache/svcguard")).resolve()


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def source_tree():
    archive = CACHE/f"buildroot-{VERSION}.tar.xz"
    if not archive.exists():
        temp = archive.with_suffix(".part")
        subprocess.run(["curl","-fLsS","--retry","3","-o",temp,
                        "https://buildroot.org/downloads/"+archive.name], check=True)
        if digest(temp) != SHA256:
            raise ValueError("Buildroot download checksum mismatch")
        temp.replace(archive)
    if digest(archive) != SHA256:
        raise ValueError("Buildroot archive checksum mismatch")
    buildroot = CACHE/f"buildroot-{VERSION}"
    if not buildroot.is_dir():
        with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
            subprocess.run(["tar","-xf",archive,"-C",tmp], check=True)
            (Path(tmp)/buildroot.name).rename(buildroot)
    return buildroot


def stage(kv, board):
    # Buildroot expands paths in Make syntax. Copy only the build inputs
    # into the space-free private cache, including both projects' build scripts.
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        dest = Path(tmp)/"board"
        shutil.copytree(EXTERNAL, dest, ignore=shutil.ignore_patterns("__pycache__"))
        src = dest/"sources"
        for project, target in ((ROOT,src), (kv,src/"kv")):
            shutil.copytree(project/"src", target/"src")
            shutil.copy2(project/"build.sh", target/"build.sh")
        shutil.copytree(kv/"include",src/"kv/include")
        (src/"bench").mkdir()
        for file in ("guest.c","study.inc"):
            shutil.copy2(ROOT/"bench"/file,src/"bench"/file)
        if board.exists():
            board.rename(Path(tmp)/"previous")
        dest.rename(board)


def build(kv, jobs):
    br = source_tree()
    board, out = CACHE/"board", CACHE/"target"
    stage(kv, board)
    env = os.environ.copy()
    env["BR2_DL_DIR"] = str(CACHE/"downloads")
    env["PATH"] = os.pathsep.join([str(CACHE/"cmake/data/bin"),str(CACHE/"tools/usr/bin"),env["PATH"]])
    if (CACHE/"tools/usr/lib").exists():
        env["LD_LIBRARY_PATH"] = str(CACHE/"tools/usr/lib")
    make = ["make","-C",str(br),f"O={out}",f"BR2_EXTERNAL={board}",f"BR2_JLEVEL={jobs}"]
    def run(*targets):
        subprocess.run(make+list(targets),env=env,check=True)

    cfg = board/"configs/svcguard_aarch64_defconfig"
    hw = board/"board/virt"
    inputs = {p.name:digest(p) for p in (cfg, hw/"linux.config", hw/"busybox.fragment")}
    stamp = out/".svcguard-inputs"
    if stamp.exists() and json.loads(stamp.read_text()) != inputs:
        raise SystemExit("Board configuration changed. Select a fresh space-free SVCGUARD_CACHE.")
    run("svcguard_aarch64_defconfig")
    stamp.write_text(json.dumps(inputs))
    config = (out/".config").read_text().splitlines()
    for key in ["BR2_PACKAGE_SVCGUARD=y","BR2_TOOLCHAIN_EXTERNAL_BOOTLIN_AARCH64_GLIBC_BLEEDING_EDGE=y",
                'BR2_LINUX_KERNEL_VERSION="6.12.117"',"BR2_TARGET_ROOTFS_SQUASHFS=y",
                "# BR2_TARGET_GENERIC_REMOUNT_ROOTFS_RW is not set"]:
        if key not in config:
            raise ValueError("Missing build setting "+key)

    releases = ROOT/"build/aarch64"
    releases.mkdir(parents=True, exist_ok=True)
    release = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"),dir=releases))
    manifest = (ROOT/"config/svcguard.conf").read_text()
    if manifest.count("autostart=false") != 1 or manifest.count("health=fixed") != 1:
        raise ValueError("Expected the reference sensor and optional kv sections")
    manifest = manifest.replace("autostart=false","autostart=true")
    for name,policy in (("stable","fixed"),("candidate","adaptive")):
        deployed = board/"sources/svcguard.conf"
        deployed.write_text(manifest.replace("health=fixed","health="+policy))
        run("svcguard-dirclean")
        run("all")
        shutil.copy2(out/"images/rootfs.squashfs",release/f"{name}.squashfs")
        shutil.copy2(deployed,release/f"{name}.conf")
        if name == "stable":
            shutil.copy2(out/"images/Image",release/"Image")
        elif digest(release/"Image") != digest(out/"images/Image"):
            raise ValueError("Kernel changed during image generation")
    for src, name in ((out/".config","buildroot.config"),(out/"build/linux-6.12.117/.config","linux.config"),
                      (out/"build/busybox-1.37.0/.config","busybox.config")):
        shutil.copy2(src,release/name)
    for key in ("UNIX","EPOLL","SIGNALFD","TIMERFD","SQUASHFS","TMPFS","VIRTIO_BLK","VIRTIO_MMIO"):
        if f"CONFIG_{key}=y" not in (release/"linux.config").read_text().splitlines():
            raise ValueError("Missing kernel feature "+key)
    compiler=out/"host/bin/aarch64-linux-gcc"
    metadata = {"buildroot":VERSION,"buildroot_sha256":SHA256,"kernel":"6.12.117",
                "bootlin":"aarch64--glibc--bleeding-edge-2024.05-1",
                "compiler":subprocess.check_output([compiler,"--version"],text=True).splitlines()[0],
                "inputs":inputs,"files":{p.name:digest(p) for p in release.iterdir()},
                "sources":{str(p.relative_to(board)):digest(p) for p in sorted(board.rglob("*")) if p.is_file()},
                "binaries":{p:digest(out/"target"/p) for p in ("usr/bin/svcguardd","usr/bin/svcctl",
                    "usr/libexec/svcguard/sensor-worker","opt/redis-project/kv-server","usr/libexec/svcguard/sg-measure")}}
    (release/"release.json").write_text(json.dumps(metadata,indent=2)+"\n")
    verify(release)
    link=releases/(".current-"+release.name)
    link.symlink_to(release.name)
    link.replace(releases/"current")
    print("Verified image bundle", release, flush=True)


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kv-source",type=Path,default=os.getenv("SVCGUARD_KV_SRC",
                        str(Path.home()/"Documents/ChatGPT/REDIS PROJECT")))
    parser.add_argument("--jobs",type=int,default=6)
    args=parser.parse_args()
    if any(c.isspace() for c in str(CACHE)) or args.jobs < 1:
        parser.error("Use a space-free cache path and a positive job count")
    if not (args.kv_source/"src/server.cpp").is_file():
        parser.error("--kv-source must identify the companion C++ server project")
    CACHE.mkdir(parents=True,mode=0o700,exist_ok=True)
    with (CACHE/"image.lock").open("a") as lock:
        fcntl.flock(lock,fcntl.LOCK_EX)
        build(args.kv_source.resolve(),args.jobs)
