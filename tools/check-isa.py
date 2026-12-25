#!/usr/bin/env python3
"""
OmniOS runs on any 64-bit PC: the x86-64 baseline (x86-64-v1), which is also
what QEMU's default processor (qemu64) offers. This check makes sure a build
really is for that baseline, and not for whatever the compiler defaults to
(GCC on Ubuntu 26.04 with the amd64v3 packages, GitHub's ubuntu-latest,
defaults to x86-64-v3: AVX2, BMI2, and a kernel built that way resets the
machine before it prints anything).

    tools/check-isa.py [--kernel-build DIR] [--allow-func REGEX] [ELF ...]

ELF files (static programs, the kernel's decompressor) are disassembled with
objdump and must not contain instructions from a later level: VEX/EVEX (AVX),
BMI1/BMI2, LZCNT, POPCNT, MOVBE, SSE3/SSSE3/SSE4, CRC32, CMPXCHG16B. (TZCNT is
allowed: compilers emit "rep bsf" for it, which older processors run as BSF.)
--allow-func skips the functions whose names match REGEX (in files that have
symbols): code that is only run after a run-time check of the processor,
like zstd's *_bmi2 functions in the kernel's decompressor (zstd compiles
them with __attribute__((target("bmi2"))) and calls them only when CPUID
reports BMI1 and BMI2).

With --kernel-build, every C object of the kernel build in DIR (its saved
.o.cmd command lines) must have been compiled with -march=x86-64 (or i386,
the 16-bit boot code): the kernel itself holds instructions of later levels
on purpose, behind run-time checks, so it is checked by how it was compiled.

Exit status 1 if anything was built for a later processor.
"""
import argparse
import os
import re
import subprocess
import sys

# not VEX: virtualisation and old protected-mode instructions starting with v
NOT_VEX = {"verr", "verw", "vmcall", "vmlaunch", "vmresume", "vmxoff", "vmxon",
           "vmptrld", "vmptrst", "vmread", "vmwrite", "vmclear", "vmfunc",
           "vmrun", "vmload", "vmsave", "vmmcall", "vmgexit"}

LATER = set("""
andn bextr blsi blsmsk blsr bzhi mulx pdep pext rorx sarx shlx shrx
lzcnt popcnt movbe crc32 cmpxchg16b
addsubps addsubpd haddps haddpd hsubps hsubpd lddqu movddup movshdup movsldup fisttp
pshufb palignr phaddw phaddd phaddsw phsubw phsubd phsubsw pabsb pabsw pabsd
pmaddubsw pmulhrsw psignb psignw psignd
pblendvb pblendw blendps blendpd blendvps blendvpd dpps dppd insertps extractps
pinsrb pinsrd pinsrq pextrb pextrd pextrq pmaxsb pmaxsd pmaxud pmaxuw pminsb pminsd
pminud pminuw pmuldq pmulld ptest pcmpeqq pcmpgtq packusdw roundps roundpd roundss
roundsd mpsadbw phminposuw movntdqa pcmpestri pcmpestrm pcmpistri pcmpistrm
pmovsxbw pmovsxbd pmovsxbq pmovsxwd pmovsxwq pmovsxdq
pmovzxbw pmovzxbd pmovzxbq pmovzxwd pmovzxwq pmovzxdq
""".split())

PREFIXES = {"rep", "repz", "repe", "repnz", "repne", "lock", "data16", "data32",
            "addr16", "addr32", "cs", "ds", "es", "fs", "gs", "ss", "notrack", "bnd",
            "xacquire", "xrelease", "rex", "rex.w", "rex.b", "rex.x", "rex.r"}


def later_instructions(path, allow=None):
    """{mnemonic: (count, first function)} of later-level instructions, and
    how many were in functions that --allow-func allows."""
    try:
        out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", "-M", "intel", path],
                             check=True, capture_output=True, text=True,
                             errors="replace").stdout
    except FileNotFoundError:
        raise SystemExit("check-isa: objdump not found (binutils)")
    except subprocess.CalledProcessError as e:
        raise SystemExit("check-isa: objdump failed on %s: %s" % (path, e.stderr.strip()))
    found = {}
    allowed = 0
    func = "?"
    for line in out.splitlines():
        m = re.match(r"^[0-9a-f]+ <(.+)>:$", line)
        if m:
            func = m.group(1)
            continue
        m = re.match(r"^\s*[0-9a-f]+:\t(.*)$", line)
        if not m:
            continue
        words = m.group(1).split()
        while words and words[0].lower() in PREFIXES:
            words = words[1:]
        if not words:
            continue
        op = words[0].lower()
        if (op.startswith("v") and op not in NOT_VEX) or op in LATER:
            if allow and allow.search(func):
                allowed += 1
                continue
            n, first = found.get(op, (0, func))
            found[op] = (n + 1, first)
    return found, allowed


def check_kernel_build(kdir):
    """The kernel's C objects that were not compiled for the baseline."""
    checked, bad = 0, []
    for root, dirs, files in os.walk(kdir):
        dirs[:] = [d for d in dirs if d not in ("scripts", "tools", "source")]
        for name in files:
            if not (name.startswith(".") and name.endswith(".o.cmd")):
                continue
            with open(os.path.join(root, name), errors="replace") as f:
                cmd = f.readline()
            # kernel objects only (host programs have no -D__KERNEL__), and
            # C only: hand-written assembly says which instructions it uses
            if "-D__KERNEL__" not in cmd or "-D__ASSEMBLY__" in cmd:
                continue
            checked += 1
            arch = re.findall(r"(?:^|\s)-march=(\S+)", cmd)
            if not arch or arch[-1] not in ("x86-64", "i386"):
                obj = os.path.relpath(os.path.join(root, name[1:-4]), kdir)
                bad.append("%s (%s)" % (obj, "-march=" + arch[-1] if arch
                                        else "no -march: the compiler's default"))
    return checked, bad


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--kernel-build", metavar="DIR")
    ap.add_argument("--allow-func", metavar="REGEX", action="append", default=[])
    ap.add_argument("elf", nargs="*")
    a = ap.parse_args()
    kdir, args = a.kernel_build, a.elf
    allow = re.compile("|".join("(?:%s)" % r for r in a.allow_func)) if a.allow_func else None
    if not kdir and not args:
        ap.error("nothing to check")
    failed = False
    if kdir:
        checked, bad = check_kernel_build(kdir)
        if not checked:
            print("check-isa: no compiled kernel objects in %s" % kdir, file=sys.stderr)
            failed = True
        elif bad:
            print("check-isa: %d of %d kernel objects were not compiled for the x86-64 "
                  "baseline, e.g.:" % (len(bad), checked), file=sys.stderr)
            for b in bad[:10]:
                print("  " + b, file=sys.stderr)
            failed = True
        else:
            print("check-isa: kernel: %d C objects compiled for the x86-64 baseline" % checked)
    for path in args:
        found, allowed = later_instructions(path, allow)
        note = (" (%d instructions of a later level in functions picked at run time, "
                "--allow-func)" % allowed) if allowed else ""
        if found:
            failed = True
            print("check-isa: %s needs a newer processor than the x86-64 baseline:"
                  % path, file=sys.stderr)
            for op, (n, func) in sorted(found.items(), key=lambda kv: -kv[1][0])[:12]:
                print("  %-12s %5d  (first in %s)" % (op, n, func), file=sys.stderr)
        else:
            print("check-isa: %s: x86-64 baseline%s" % (path, note))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
