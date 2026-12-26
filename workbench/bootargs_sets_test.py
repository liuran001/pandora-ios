#!/usr/bin/env python3
"""The kernel's sets of boot arguments (kernel/patches/0002: pexpert/arm/pe_bootargs.c), its own code compiled for this computer: which switches a
line with set=A or set=A,B gets, that a switch on the line wins, and that what user space sees stays under its 1024 bytes."""
import glob, os, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def source():
    with open(glob.glob(ROOT + "/kernel/patches/0002*.patch")[0], encoding="utf-8") as file:
        patch = file.read()
    start = patch.index("diff --git a/pexpert/arm/pe_bootargs.c")
    added = [line[1:] for line in patch[start:patch.index("diff --git", start + 10)].split("\n") if line[:1] == "+" and line[:3] != "+++"]
    text = "\n".join(added)
    return text[text.index("#define HAKIOS_BOOTARGS_QUIET"):text.index("\tchar *given")]


class Sets(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        c = os.path.join(cls.dir.name, "t.c")
        with open(c, "w", encoding="utf-8") as out:
            out.write("#define _GNU_SOURCE\n#include <stdbool.h>\n#include <stdio.h>\n#include <string.h>\n#define strlcpy my_strlcpy\n"
                      "static size_t my_strlcpy(char *d, const char *s, size_t n) { snprintf(d, n, \"%s\", s); return strlen(s); }\n" + source() +
                      "\nint main(int c, char **v) { (void)c; hakios_bootargs_make(v[1], v[2], (unsigned)strlen(v[2]) + 1); puts(hakios_bootargs);"
                      " printf(\"%u\\n\", hakios_bootargs_left_out); return 0; }\n")
        cls.exe = os.path.join(cls.dir.name, "t")
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wno-unused-variable", "-o", cls.exe, c], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def line(self, given, board="pandora"):
        out, left = subprocess.run([self.exe, given, board], capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(left, "0", "switches left out")
        seen, _, quiet = out.partition(" kernel_only=1")
        self.assertLess(len(seen), 1022, "too long for user space")
        words = out.split()
        keys = [w.split("=")[0] for w in words]
        self.assertEqual(sorted(k for k in set(keys) if keys.count(k) > 1), [], "named twice")
        return seen.split(), quiet.split()

    def test_none(self):
        seen, quiet = self.line("-v")
        self.assertIn("gpu=1", seen)
        self.assertNotIn("dual_sim=1", seen)
        self.assertEqual(quiet, [])
        self.assertEqual(self.line("set=mainly")[1], [])
        self.assertEqual(self.line("set=")[1], [])

    def test_one(self):
        seen, quiet = self.line("set=main x=1")
        self.assertIn("dual_sim=1", seen)
        self.assertIn("batt_intel=1", quiet)
        self.assertNotIn("irq_ipcc=1", quiet)

    def test_two(self):
        for given in ("set=main,calm", "x=1 set=calm,main y=2"):
            seen, quiet = self.line(given)
            self.assertIn("dual_sim=1", seen)
            self.assertIn("ls_keep=1", seen)
            self.assertIn("irq_ipcc=1", quiet)
            self.assertNotIn("wifi_irq=1", quiet)
        self.assertIn("batt_intel=2", self.line("set=main,new")[1])
        self.assertIn("dual_sim=1", self.line("set=none,main")[0])

    def test_next(self):
        seen, quiet = self.line("set=main,next")
        self.assertIn("tap_wake=1", seen)
        self.assertIn("wifi_sae=1", quiet)
        self.assertNotIn("irq_ipcc=1", quiet)
        seen, quiet = self.line("set=main,new,next")
        self.assertIn("tap_wake=1", seen)
        self.assertIn("irq_ipcc=1", quiet)
        self.assertIn("bt_irq=1", quiet)
        for key in ("usb=1", "iris_enc=1"):
            self.assertNotIn(key, seen + quiet)

    def test_day(self):
        seen, quiet = self.line("set=main,day")
        for key in ("wl_hint=1", "bl_smooth=1", "gpu_tlbva=1", "llcc8=1"):
            self.assertIn(key, quiet)
        # (everything at once: the longest line there is, with what the loader puts in front of it)
        seen, quiet = self.line("debug=0x8 serial=3 lowdma=0xffffffff lowdma_mb=128 rd=md0 hv_wdt_pet=1 ufs_shared_pa=0x0000000000000000 "
                                "loader_return_after=0 sb_delay=8 bootcpu=1 cpus=7 torch=3 island=2622 buttons=1 identity=0123456789abcdef ufs=2 "
                                "ufs_write=1 untethered=1 spk_gain=20 ims_nas2e_off=1 cam=5 store_owned=1 store_account=1 voice_rec=3 m2v_aegir=1 "
                                "gpu8_ifpc=1 iris=2 ccidx=1 clock_still=1 cam_cached=1 lockdown_nofp=1 set=main,new,next,day tu_gen8=255 iris_enc=1 "
                                "usb=1 charge=3 store_session=1 apple_auth=1 apple_nac_local=1 apple_ne_vpn=1")
        self.assertIn("apple_nac_local=1", seen)
        self.assertIn("gpu=1", seen)
        self.assertIn("voice_rx=1", quiet)

    def test_the_line_wins(self):
        seen, quiet = self.line("set=main,new irq_ipcc=0 m2v_memoryless=0")
        self.assertIn("irq_ipcc=0", seen)
        self.assertNotIn("irq_ipcc=1", quiet)
        self.assertNotIn("m2v_memoryless=1", seen)
        # (12-26: the Home Screen's icons were half drawn, which is laid to it: only by its own word)
        self.assertNotIn("m2v_ordered=1", self.line("set=main,new,next,day")[0])

    def test_the_longest(self):
        self.line("set=main,new,next " + "a" * 470 + "=1")

    def test_another_board(self):
        self.assertNotIn("irq_ipcc=1", self.line("set=main,new", "popsicle")[1])


if __name__ == "__main__":
    unittest.main(argv=sys.argv)
