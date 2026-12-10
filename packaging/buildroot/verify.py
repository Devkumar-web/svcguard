#!/usr/bin/env python3
"""Verify both deployed filesystems against the release inventory without mounting them."""
import argparse
from pathlib import Path
import hashlib
import json
import shutil
import subprocess
from qemu import ROOT, CACHE, sha


def verify(bundle):
    info=json.loads((bundle/"release.json").read_text())
    tool=CACHE/"target/host/bin/unsquashfs"
    if not tool.exists():
        tool=shutil.which("unsquashfs")
    if not tool:
        raise RuntimeError("Install squashfs-tools or use the Buildroot host tools")
    for file,digest in info["files"].items():
        if Path(file).name!=file or sha(bundle/file)!=digest:
            raise ValueError("Unexpected bundle file or digest "+file)
    for name in ("stable","candidate"):
        files=info["binaries"]|{"etc/svcguard/svcguard.conf":info["files"][name+".conf"]}
        for path,source in (("usr/libexec/svcguard/stubborn","stubborn"),
                            ("usr/libexec/svcguard/guest-test","guest-test"),
                            ("opt/redis-project/server","kv-run"),
                            ("etc/sv/svcguard/run","run"),("etc/default/seedrng","seedrng"),
                            ("etc/init.d/S60svcguard","S60svcguard"),("etc/init.d/S99evaluation","S99evaluation")):
            files[path]=info["sources"]["board/virt/"+source]
        for file,expected in files.items():
            data=subprocess.check_output([tool,"-processors","2","-cat",bundle/(name+".squashfs"),file])
            if hashlib.sha256(data).hexdigest()!=expected:
                raise ValueError("Incorrect deployed file "+file)
        print(name,"verified",len(files),"files")
    fixed=(bundle/"stable.conf").read_text()
    if fixed.count("health=fixed")!=1 or fixed.replace("health=fixed","health=adaptive")!=(bundle/"candidate.conf").read_text():
        raise ValueError("Policy pair mismatch")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle",type=Path,nargs="?",default=ROOT/"build/aarch64/current")
    verify(parser.parse_args().bundle.resolve(strict=True))
