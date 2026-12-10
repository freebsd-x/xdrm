#!/usr/bin/env python3
"""Pack the FreeBSD-X desktop for the VM test: a UFS image mounted as the
guest's /home/wheel, with the checkout's binaries (stripped) at the paths they
have here, and under usrlocal/ what they need of /usr/local.

    pack-desktop.py COMPOSITOR-BINARY STAGE-DIR
"""
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.realpath(os.path.join(os.path.dirname(__file__), "../../.."))
BINS = ["xshell", "xlogin", "lockscreen", "xfetch", "xwayland-bridge",
        "calculator", "terminal", "settings_app", "files", "texteditor", "notes",
        "freebsdx-headless-capture"]
# Opened by name at run time (no NEEDED entry points at them), or data.
PLUGINS = ["/usr/local/lib/libvulkan_lvp.so"]
DATA = ["/usr/local/share/vulkan/icd.d/lvp_icd.x86_64.json",
        "/usr/local/etc/fonts", "/usr/local/share/fontconfig",
        "/usr/local/share/fonts/nanum", "/usr/local/share/fonts/dejavu",
        "/usr/local/share/X11/xkb", "/usr/local/share/xkeyboard-config-2",
        "/usr/local/share/libinput", "/usr/local/share/drirc.d"]
NOTO = re.compile(r"NotoSans(Mono|Symbols2?|Hebrew|Arabic)?-(Regular|Bold)\.|NotoColorEmoji"
                  r"|NotoSansCJKkr-Regular")


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.isdir(src):
        shutil.copytree(src, dst, symlinks=False, ignore_dangling_symlinks=True, dirs_exist_ok=True)
    else:
        shutil.copy2(src, dst)


def needed(binary):
    """Every library the binary loads, as absolute paths."""
    out = subprocess.run(["ldd", binary], capture_output=True, text=True).stdout
    if "not found" in out:
        sys.exit(f"{binary}: missing libraries:\n{out}")
    return re.findall(r"=> (/\S+) \(", out)


def main():
    compositor, stage = sys.argv[1:]
    shutil.rmtree(stage, ignore_errors=True)
    out = os.path.join(ROOT, "out")
    sout = os.path.join(stage, "freebsd-x/out")
    slocal = os.path.join(stage, "usrlocal")
    os.makedirs(sout)
    os.makedirs(slocal + "/bin")

    programs = {b: f"{out}/{b}" for b in BINS}
    programs["freebsdx"] = compositor
    libs = set()
    for name, src in programs.items():
        libs.update(needed(src))
        subprocess.check_call(["strip", "-o", f"{sout}/{name}", src])
    # The session daemon from the compositor's own build; fontconfig's tool to look with.
    for src in (os.path.join(os.path.dirname(compositor), "xsessiond"), "/usr/local/bin/fc-match"):
        libs.update(needed(src))
        subprocess.check_call(["strip", "-o", f"{slocal}/bin/{os.path.basename(src)}", src])
    for p in PLUGINS:
        libs.add(p)
        libs.update(needed(p))
    for lib in sorted(libs):
        if lib.startswith("/usr/local/"):
            copy(os.path.realpath(lib), slocal + lib[len("/usr/local"):])
        elif lib.startswith(ROOT):
            copy(os.path.realpath(lib), os.path.join(stage, "freebsd-x", os.path.relpath(lib, ROOT)))
        elif not lib.startswith(("/lib/", "/usr/lib/")):
            sys.exit(f"library from an unexpected place: {lib}")

    for d in DATA:
        if os.path.exists(d):
            copy(d, slocal + d[len("/usr/local"):])
    noto = "/usr/local/share/fonts/noto"
    for f in sorted(os.listdir(noto)):
        if NOTO.match(f):
            copy(f"{noto}/{f}", f"{slocal}/share/fonts/noto/{f}")
    copy(f"{ROOT}/apps", f"{stage}/freebsd-x/apps")
    # Compiled shaders, beside the binaries.
    for base, _, files in os.walk(out):
        for f in files:
            if f.endswith(".spv"):
                src = os.path.join(base, f)
                copy(src, os.path.join(sout, os.path.relpath(src, out)))
    for junk in subprocess.check_output(["find", stage, "-name", ".git", "-prune", "-print0"]).split(b"\0"):
        if junk:
            shutil.rmtree(junk)


main()
