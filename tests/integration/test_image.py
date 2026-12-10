"""Replay retained traces and prove the release checks reject damaged evidence."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/"packaging/buildroot"))
sys.path.insert(0,str(ROOT/"bench"))
import qemu
import analyze


class EvidenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def completed(pattern):
            runs=[p for p in (ROOT/"results").glob(pattern) if not (p/"INCOMPLETE").exists()]
            if not runs:
                raise unittest.SkipTest("No completed "+pattern+" run to replay")
            return max(runs)
        cls.gate=completed("phase6-gate-*")
        cls.release=json.loads((cls.gate/"release.json").read_text())
        cls.log=(cls.gate/"1-stable-check.log").read_text()
        cls.pilot=(completed("phase7-pilot-*")/"1-stable-pilot.log").read_text()

    def test_gate_replay(self):
        for i,(image,mode) in enumerate([("stable","check"),("candidate","dirty"),
                                          ("candidate","check"),("stable","check")],1):
            text=(self.gate/f"{i}-{image}-{mode}.log").read_text()
            qemu.validate(text,mode,image,self.release)

    def test_damaged_transcript(self):
        for marker in ["SG_READY","SG_ACCESS","SG_PONG","SG_RESTART","SG_PASS","Svcguard shutdown clean",
                       "reboot: Power down",self.release["files"]["stable.conf"]]:
            with self.subTest(marker=marker), self.assertRaises(ValueError):
                qemu.validate(self.log.replace(marker,"missing"),"check","stable",self.release)
        for log in [self.log+"\nSG_FAIL\n",self.log.replace(" fixed\n"," adaptive\n")]:
            with self.assertRaises(ValueError):
                qemu.validate(log,"check","stable",self.release)

    def test_incomplete_batch_and_event_loss(self):
        for corrupt in [self.pilot.replace("SG_BATCH_END","",1),
                        self.pilot.replace("overwritten=0 sequence=1 ","overwritten=1 sequence=1 ",1),
                        self.pilot.replace("SG_TRIAL 1,","MISSING 1,",1)]:
            with tempfile.TemporaryDirectory() as tmp, self.assertRaises(ValueError):
                analyze.evaluate(Path(tmp),"pilot",corrupt.splitlines())

    def test_resources_and_limits(self):
        lines=["SG_CONFIG [service s0]","SG_ELAPSED 60000000000"]
        lines += [f"SG_RESOURCE {s*10**9},1536,{s},100,28,8,0,24" for s in range(0,61,5)]
        with tempfile.TemporaryDirectory() as tmp:
            out=Path(tmp)
            self.assertTrue(analyze.resource(out,"load",lines)["passed"])
            self.assertFalse(analyze.resource(out,"load",lines[:-1]+[lines[-1].replace(",60,",",160,")])["passed"])
            with self.assertRaises(ValueError):
                analyze.resource(out,"load",lines[:-1])


if __name__=="__main__":
    unittest.main()
