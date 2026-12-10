#!/usr/bin/env python3
"""Boot a verified local bundle on a disposable, network-isolated AArch64 virt machine."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
CACHE = Path(os.getenv("SVCGUARD_CACHE", Path.home()/".cache/svcguard")).resolve()
MODES = ("gate","demo","idle","load","soak","pilot","study")


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def validate(log, mode, name, release):
    boot = re.search(r"^SG_BOOT (\w+) aarch64 (\S+) ([0-9a-f-]{36})$", log, re.M)
    ready = re.search(r"^SG_READY ([0-9a-f]{32}) (fixed|adaptive)$", log, re.M)
    policy = "fixed" if name == "stable" else "adaptive"
    if not boot or boot[1] != mode or not boot[2].startswith(release["kernel"]+"-") or not ready or ready[2] != policy:
        raise ValueError("Missing or unexpected kernel, mode, instance or policy")
    required = ["SG_ACCESS uid=410 other_uid=411 denied", "SG_PONG",
                release["files"][name+".conf"]+"  /etc/svcguard/svcguard.conf"]
    for binary in ("usr/bin/svcguardd","opt/redis-project/kv-server"):
        required.append(release["binaries"][binary]+"  /"+binary)
    if mode=="pilot":
        required += ["SG_UNSAFE_REFUSED"]
    if mode=="demo":
        required += ["SG_BATCH_END","cause=watchdog_timeout","event=kill"]
    if mode == "dirty":
        required += ["SG_DIRTY_REFUSED","Svcguard refused dirty runtime.","Restarting system"]
    else:
        required += ["SG_PASS "+mode,"reboot: Power down"]
        if "Svcguard shutdown clean" not in log.split("SG_PASS "+mode)[-1]:
            raise ValueError("Init did not confirm clean shutdown")
    if mode in ("demo","check"):
        required += ["SG_RESTART OK STATUS"]
        if log.count("SG_PONG")<2:
            raise ValueError("No second application response")
    for token in required:
        if token not in log:
            raise ValueError("Missing "+token)
    if any(s in log for s in ("SG_FAIL","SG_ERROR","Kernel panic","BUG:","Oops:")):
        raise ValueError("Guest failure")
    return dict(boot=boot[3],kernel=boot[2],instance=ready[1],policy=policy,mode=mode,image=name)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=MODES)
    parser.add_argument("--bundle", type=Path, default=ROOT/"build/aarch64/current")
    args=parser.parse_args()
    bundle=args.bundle.resolve(strict=True)
    release=json.loads((bundle/"release.json").read_text())
    for file in ("Image","stable.squashfs","candidate.squashfs","stable.conf","candidate.conf"):
        if sha(bundle/file)!=release["files"][file]:
            raise ValueError("Bundle checksum mismatch for "+file)
    env=os.environ.copy()
    private=CACHE/"tools/usr"
    binary=private/"bin/qemu-system-aarch64"
    if binary.exists():
        env["LD_LIBRARY_PATH"]=str(private/"lib")
    else:
        binary="qemu-system-aarch64"
    prefix="phase6" if args.mode in ("gate","demo") else "phase7"
    (ROOT/"results").mkdir(exist_ok=True)
    out=Path(tempfile.mkdtemp(dir=ROOT/"results",prefix=time.strftime(f"{prefix}-{args.mode}-%Y%m%dT%H%M%SZ-",time.gmtime())))
    print(out,flush=True)
    flag=out/"INCOMPLETE"
    flag.touch()
    shutil.copy2(bundle/"release.json",out)
    shutil.copy2(bundle/"stable.conf",out/"manifest.conf")
    shutil.copy2(bundle/"candidate.conf",out)
    info=dict(host=platform.uname()._asdict(),load=os.getloadavg(),logical_cpus=os.cpu_count(),
              bundle=bundle.name,mode=args.mode,commands=[],boots=[],
              qemu=subprocess.check_output([binary,"--version"],env=env,text=True).splitlines()[0])
    def save():
        (out/"environment.json").write_text(json.dumps(info,indent=2)+"\n")
    sequence=[("stable","check"),("candidate","dirty"),("candidate","check"),("stable","check")]
    if args.mode!="gate":
        sequence=[("stable",args.mode)]
    for i,(name,mode) in enumerate(sequence,1):
        cmd=[str(binary),"-machine","virt","-cpu","cortex-a53","-accel","tcg,thread=multi",
             "-smp","2","-m","256","-nodefaults","-display","none","-serial","stdio",
             "-monitor","none","-nic","none","-no-reboot","-kernel","Image",
             "-object","rng-random,id=rng0,filename=/dev/urandom","-device","virtio-rng-device,rng=rng0",
             "-drive",f"file={name}.squashfs,format=raw,if=none,id=os,readonly=on",
             "-device","virtio-blk-device,drive=os","-append",
             f"root=/dev/vda rootfstype=squashfs ro rootwait console=ttyAMA0 panic=1 svcguard.test={mode}"]
        info["commands"].append(cmd)
        save()
        path=out/f"{i}-{name}-{mode}.log"
        with path.open("wb") as log:
            subprocess.run(cmd,env=env,cwd=bundle,stdin=subprocess.DEVNULL,stdout=log,
                           stderr=subprocess.STDOUT,check=True,
                           timeout=dict(soak=3900,study=2700,pilot=600,idle=150,load=150).get(mode,90))
        boot=validate(path.read_text(errors="replace"),mode,name,release)
        if any(old["boot"]==boot["boot"] or old["instance"]==boot["instance"] for old in info["boots"]):
            raise ValueError("Boot or daemon identity reused")
        info["boots"].append(boot)
        save()
        print("PASS",name,mode,boot["instance"],flush=True)
    if prefix=="phase7":
        subprocess.run(["python3",ROOT/"bench/analyze.py",out],check=True)
    flag.unlink()
    if prefix=="phase7" and not json.loads((out/"summary.json").read_text())["passed"]:
        raise SystemExit("Complete measurements are outside release targets")


if __name__=="__main__":
    main()
