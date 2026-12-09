#!/usr/bin/env python3
"""Tests for the harness that run without the game: python harness/tests/test_harness.py

- capture container round trip (Python writer and reader)
- SPU job record -> replay -> replay: the two replays and the recording agree, byte for byte
- a changed job is caught (registers, local store, guest memory, mailbox) and a job that reads
  memory the capture never saw reports a divergence
- the log parser and budget table on lines printed with the old port's own printf formats
- the save list cellSaveData hands the game: newest first, and SAVEDATA_FIRST wins
Needs a C compiler (cc, gcc or clang) for the C parts; those tests are skipped without one.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "capture"))
sys.path.insert(0, os.path.join(ROOT, "bench"))
import budget  # noqa: E402
import capdiff  # noqa: E402
import parse_log  # noqa: E402
import ps3cap  # noqa: E402

CC = next((c for c in (os.environ.get("CC"), "cc", "gcc", "clang") if c and shutil.which(c)), None)


def build(tmp: str, name: str, *srcs: str) -> str:
    exe = os.path.join(tmp, name + (".exe" if os.name == "nt" else ""))
    subprocess.run([CC, "-std=c99", "-O2", "-Wall", "-Wextra", "-o", exe, *srcs], check=True)
    return exe


class ContainerTest(unittest.TestCase):
    def test_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = os.path.join(tmp, "x.ps3cap")
            evs = [ps3cap.Event(ps3cap.EV_READ, 0, 0x40, 0x1000, 0, b"abc"),
                   ps3cap.Event(ps3cap.EV_CH_WRITE, 0, 28, 0, 0xDEADBEEF)]
            ps3cap.write(p, [ps3cap.Chunk("META", 0, json.dumps({"kind": "t"}).encode()),
                             ps3cap.Chunk("EVTS", 0, ps3cap.pack_events(evs)),
                             ps3cap.Chunk("MEMS", 1, ps3cap.pack_mems({0x2000: b"\x01\x02\x03\x04\x05"}))])
            c = ps3cap.read(p)
            self.assertEqual(c.meta["kind"], "t")
            got = c.events()
            self.assertEqual([(e.kind, e.ch, e.ea, e.value, e.data) for e in got],
                             [(e.kind, e.ch, e.ea, e.value, e.data) for e in evs])
            self.assertEqual(c.mems(), {0x2000: b"\x01\x02\x03\x04\x05"})

    def test_rejects_other_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = os.path.join(tmp, "x.ps3cap")
            with open(p, "wb") as f:
                f.write(b"not a capture at all")
            with self.assertRaises(ValueError):
                ps3cap.read(p)


@unittest.skipIf(CC is None, "no C compiler")
class SpuJobReplayTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.exe = build(cls.tmp, "mock_job", os.path.join(HERE, "mock_job.c"), os.path.join(ROOT, "spujob", "spu_jobcap.c"))
        cls.cap = os.path.join(cls.tmp, "job.ps3cap")
        subprocess.run([cls.exe, "record", cls.cap], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def replay(self, name: str, bug: int = 0) -> str:
        out = os.path.join(self.tmp, name)
        subprocess.run([self.exe, "replay", self.cap, out, str(bug)], check=True, capture_output=True)
        return out

    def diff(self, a: str, b: str) -> dict:
        return capdiff.compare(capdiff.end_state(ps3cap.read(a), a), capdiff.end_state(ps3cap.read(b), b), set(), 20)

    def test_capture_contents(self):
        c = ps3cap.read(self.cap)
        m = c.meta
        self.assertEqual(m["kind"], "spu_job")
        self.assertEqual((m["entry_pc"], m["return_pc"], m["resident_ovl"]), (0x4000, 0x0A2C, 205))
        self.assertEqual(m["external_changes"], 1)   # the contended PUTLLC: another "SPU" moved the line
        kinds = [e.name for e in c.events()]
        self.assertEqual(kinds, ["CH_READ", "READ", "WRITE", "ATOM_READ", "ATOM_WRITE", "ATOM_READ", "ATOM_WRITE", "CH_WRITE", "CH_READ"])

    def test_replay_is_deterministic_and_matches_the_recording(self):
        r1, r2 = self.replay("r1.ps3cap"), self.replay("r2.ps3cap")
        with open(r1, "rb") as f1, open(r2, "rb") as f2:
            self.assertEqual(f1.read(), f2.read(), "two replays of one capture must be byte-identical")
        rep = self.diff(self.cap, r1)
        self.assertTrue(rep["identical"], capdiff.render(rep, "capture", "replay"))
        self.assertEqual(ps3cap.read(r1).meta["divergences"], 0)

    def test_changed_job_is_caught(self):
        rep = self.diff(self.cap, self.replay("bug1.ps3cap", 1))
        self.assertFalse(rep["identical"])
        self.assertEqual([r["reg"] for r in rep["regs"]], [3])
        self.assertTrue(rep["ls"])
        self.assertTrue(rep["mem_diff"])
        self.assertIsNotNone(rep["channel_writes"])

    def test_read_outside_capture_is_a_divergence(self):
        out = self.replay("bug2.ps3cap", 2)
        meta = ps3cap.read(out).meta
        self.assertEqual(meta["divergent_read_bytes"], 16)
        self.assertFalse(self.diff(self.cap, out)["identical"])

    def test_replay_gate(self):
        sys.path.insert(0, os.path.join(ROOT, "spujob"))
        import replay_check
        d = os.path.join(self.tmp, "gate")
        os.makedirs(d, exist_ok=True)
        shutil.copy(self.cap, os.path.join(d, "good.ps3cap"))
        shutil.copy(self.cap, os.path.join(d, "bad.ps3cap"))
        for r in (1, 2):
            subprocess.run([self.exe, "replay", self.cap, os.path.join(d, f"good.result{r}.ps3cap")], check=True, capture_output=True)
        subprocess.run([self.exe, "replay", self.cap, os.path.join(d, "bad.result1.ps3cap")], check=True, capture_output=True)
        subprocess.run([self.exe, "replay", self.cap, os.path.join(d, "bad.result2.ps3cap"), "1"], check=True, capture_output=True)
        self.assertEqual(replay_check.main(["--captures", d, "--results-only"]), 1)
        with open(os.path.join(d, "replay_report.json")) as f:
            rep = {r["capture"]: r for r in json.load(f)}
        self.assertTrue(rep["good.ps3cap"]["ok"])
        self.assertFalse(rep["bad.ps3cap"]["deterministic"])
        self.assertTrue(rep["bad.ps3cap"]["matches_live"])

    def test_capdiff_cli_exit_codes(self):
        r1 = self.replay("cli1.ps3cap")
        self.assertEqual(capdiff.main([self.cap, r1]), 0)
        self.assertEqual(capdiff.main([self.cap, self.replay("cli2.ps3cap", 1)]), 1)
        self.assertEqual(capdiff.main([self.cap, os.path.join(self.tmp, "missing.ps3cap")]), 2)


@unittest.skipIf(CC is None, "no C compiler")
class LogParserTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        exe = build(cls.tmp, "fake_log", os.path.join(HERE, "fake_log.c"))

        def log(name, *a):
            p = os.path.join(cls.tmp, name)
            with open(p, "w") as f:
                subprocess.run([exe, *map(str, a)], check=True, stdout=f)
            return p
        cls.log_a = [log(f"a{i}.log", 12, 20.0 + 0.1 * i, 6.0, 3.0) for i in range(3)]
        cls.log_b = [log(f"b{i}.log", 12, 16.0 + 0.1 * i, 3.0, 3.0) for i in range(3)]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def parsed(self, p):
        with open(p) as f:
            return parse_log.parse_lines(f)

    def test_every_line_kind_parses(self):
        r = self.parsed(self.log_a[0])
        self.assertEqual(len(r["framepct"]), 12)
        self.assertEqual(len(r["rfbound"]), 12)
        self.assertEqual(len(r["frame78"]), 12)
        self.assertEqual(len(r["framepct_run"]), 1)
        self.assertEqual(len(r["gpuprof"]), 12)
        self.assertEqual(r["gpuprof"][0]["passes"][0]["name"], "main color")
        self.assertEqual({x["w"] for x in r["laneprof"]}, {2, 6})
        self.assertEqual(r["laneprof"][0]["cats"]["dma"], 12.0)
        self.assertEqual(len(r["perf"]), 1)
        self.assertEqual(r["perf"][0]["guest_pct"], 50)
        self.assertEqual(r["abfps"][0]["fps"], 50)
        self.assertEqual(r["telem"][0]["syscall_pct"], 25.0)
        self.assertEqual(r["spurs_telem"][0]["work_pct"], 60)
        self.assertEqual(r["spikes"][0]["by"], "guest")
        self.assertIn("SOMETHING_NEW", r["tags"])
        w = r["framepct"][0]
        self.assertAlmostEqual(w["fps"], 50.0, places=2)
        self.assertAlmostEqual(w["taskwait_all_ms"], 6.0)
        self.assertEqual(w["slow_by"], "gpu 2 fifo 4")
        self.assertAlmostEqual(r["rfbound"][0]["fence_ms"], 3.0)

    def test_trim_keeps_the_tail(self):
        r = parse_log.trim_to_measurement(self.parsed(self.log_a[0]), 30)
        self.assertEqual([x["t"] for x in r["framepct"]], [70.0, 75.0, 80.0, 85.0, 90.0, 95.0, 100.0])
        self.assertEqual(len(r["rfbound"]), 7)

    def test_budget_table(self):
        a = budget.aggregate([budget.parse_log.trim_to_measurement(self.parsed(p), 30) for p in self.log_a])
        b = budget.aggregate([budget.parse_log.trim_to_measurement(self.parsed(p), 30) for p in self.log_b])
        self.assertAlmostEqual(a["frame_ms"]["mean"], 20.1, places=2)
        self.assertAlmostEqual(a["guest_main_ms"]["mean"], 20.1 - 6.0 - 3.0, places=2)
        self.assertEqual(a["frame_ms"]["n"], 3)
        rows = budget.table([("old", a), ("new", b)])
        byname = {r[0]: r for r in rows}
        self.assertIn("better", byname["Frame time (ms)"][3])
        self.assertIn("better", byname["Average fps"][3])
        self.assertIn("Main-thread guest code, derived (ms)", byname)
        self.assertIn("SPU lane w2 busy (% of time)", byname)

    def test_budget_cli(self):
        md = os.path.join(self.tmp, "t.md")
        self.assertEqual(budget.main(["--a", *self.log_a, "--b", *self.log_b, "--measure-seconds", "30", "--md", md]), 0)
        with open(md) as f:
            self.assertIn("| Average fps |", f.read())


@unittest.skipIf(CC is None or os.name == "nt", "no C compiler (or Windows: the stubs are for cc/gcc/clang)")
class SaveListTest(unittest.TestCase):
    """inFamous resumes from the first save in the list: the autosave must not win by name."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, "savedata_list")
        rt = os.path.join(os.path.dirname(ROOT), "ps3recomp")
        subprocess.run([CC, "-std=gnu99", "-w", "-I", os.path.join(rt, "include"), "-I", os.path.join(rt, "libs", "system"),
                        "-o", cls.exe, os.path.join(HERE, "savedata_list.c")], check=True)
        cls.root = os.path.join(cls.tmp, "savedata")
        for name, sub, t in (("BLES00000_INFAMOUS_0", "(Autosave) 6. Blood Trail", 1000),
                             ("BLES00000_INFAMOUS_1", "6. Blood Trail", 2000)):
            os.makedirs(os.path.join(cls.root, name))
            sfo = os.path.join(cls.root, name, "PARAM.SFO")
            with open(sfo, "w") as f:
                f.write(f"TITLE=inFamous\nSUB_TITLE={sub}\nLIST_PARAM=\n")
            os.utime(sfo, (t, t))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def order(self, sort_type=0, sort_order=0, first=None):
        env = dict(os.environ, SAVEDATA_ROOT=self.root)
        env.pop("SAVEDATA_FIRST", None)
        if first:
            env["SAVEDATA_FIRST"] = first
        out = subprocess.run([self.exe, str(sort_type), str(sort_order)], env=env, check=True,
                             capture_output=True, text=True).stdout
        return [l[4:] for l in out.splitlines() if l.startswith("DIR ")]

    def test_newest_first(self):
        self.assertEqual(self.order(0, 0), ["BLES00000_INFAMOUS_1", "BLES00000_INFAMOUS_0"])
        self.assertEqual(self.order(0, 1), ["BLES00000_INFAMOUS_0", "BLES00000_INFAMOUS_1"])

    def test_by_subtitle(self):
        self.assertEqual(self.order(1, 1), ["BLES00000_INFAMOUS_0", "BLES00000_INFAMOUS_1"])

    def test_savedata_first(self):
        self.assertEqual(self.order(0, 1, first="BLES00000_INFAMOUS_1")[0], "BLES00000_INFAMOUS_1")
        self.assertEqual(self.order(0, 0, first="missing")[0], "BLES00000_INFAMOUS_1")


if __name__ == "__main__":
    unittest.main(verbosity=2)
