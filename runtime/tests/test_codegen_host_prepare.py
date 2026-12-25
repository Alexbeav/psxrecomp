#!/usr/bin/env python3
"""The setup host's --prepare: when it builds, when the game is already built, and
which disc of a set it asks for.

Builds the real host into a stand-in setup program with a made-up BIOS image as
the pinned one. The project's CLI is a stand-in that records its arguments and
fails, so nothing is generated or built: a case only shows whether --prepare
went on to generate. Runs in the closed environment of the hand-over test.

Without recomp-ui or a C compiler it says SKIP and exits 77.
"""

from __future__ import annotations

from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import zlib

from test_codegen_host_handover_launcher import (
    ROOT, SKIPPED, find_recomp_ui, host_environment, make_project)

BIOS = b"made-up BIOS image\n"

SETUP_HOST = """
#include "psx_bios_known_images.h"
static const PsxKnownBiosImage made_up_bios = { "SCPH5552", "SCPH-5552", 0x%08Xu, %du };
#define psx_expected_bios() (&made_up_bios)
#include "psxrecomp_codegen_host.c"
int recomp_launcher_relaunch_exe(char* o, size_t c) { (void)o; (void)c; return 0; }
int main(int argc, char** argv) {
    PsxrecompCodegenHostConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cmake_target       = "psx-runtime";
    cfg.exe_basename       = "Probe";
    cfg.build_dir_name     = "build-release";
    cfg.gen_marker_relpath = "generated/SCUS_943.51_dispatch.c";
    psxrecomp_codegen_host_forward_if_built(&cfg, argc, argv);
    return 3;
}
""" % (zlib.crc32(BIOS), len(BIOS))

CLI = """
import os, sys
with open(os.environ["PREPARE_CLI_OUT"], "a", encoding="utf-8") as f:
    f.write("\\n".join(sys.argv[1:]) + "\\n")
sys.exit(1)
"""


def missing_discs(tmp: Path, host_exe: Path, disc: Path) -> int:
    """A two-disc game: the input id the launcher gets for a disc that is missing."""
    project = tmp / "set"
    make_project(project, "psxrecomp")
    (project / "game.toml").write_text('[game]\ndiscs = ["disc/1.cue", "disc/2.cue"]\n', encoding="utf-8")
    (project / "VERSION").write_text("1.0\n", encoding="utf-8")
    exe = project / host_exe.name
    shutil.copy2(host_exe, exe)
    env = host_environment(tmp / "sandbox set")
    env["PSXRECOMP_PROJECT_ROOT"] = str(project)
    failures = 0
    for args, asked in (([], "disc1"), (["--disc1=", "--disc2=%s" % disc], "disc1"),
                        (["--disc2=%s" % disc], "disc1"), (["--disc1=%s" % disc], "disc2")):
        run = subprocess.run([str(exe), "--prepare"] + args, capture_output=True, text=True,
                             encoding="utf-8", errors="replace", env=env, cwd=str(project), timeout=120)
        ok = run.returncode == 2 and ("wrong-input %s " % asked) in run.stdout
        print("%s: a two-disc game with %s asks for %s"
              % ("ok" if ok else "FAIL", [a.split("=")[0] for a in args] or "no disc", asked))
        if not ok:
            print("  exit %d\n%s\n%s" % (run.returncode, run.stdout[-800:], run.stderr[-800:]))
            failures += 1
    return failures


def set_from_the_manifest(tmp: Path, host_exe: Path, bios: Path) -> int:
    """The arguments recomplauncher_manifest.py writes for a two-disc game that
    needs a BIOS: they build, and once built from these discs it is already built."""
    sys.path.insert(0, str(ROOT / "tools"))
    import recomplauncher_manifest
    project = tmp / "set from the manifest"
    make_project(project, "psxrecomp")
    (project / "game.toml").write_text(
        '[game]\nname = "Made Up"\ndiscs = ["a.cue", "b.cue"]\n'
        'disc_serials = ["SCUS-94351", "SCUS-94352"]\n\n[runtime]\nopenbios = false\n',
        encoding="utf-8")
    (project / "VERSION").write_text("1.0\n", encoding="utf-8")
    (project / "psxrecomp" / "psxrecomp_cli.py").write_text(CLI, encoding="utf-8")
    (project / "build-release" / ("Probe" + host_exe.suffix)).write_bytes(b"")
    picked = {"disc1": tmp / "my dumps" / "one.cue", "disc2": tmp / "my dumps" / "two.cue",
              "bios": bios}
    for name in ("disc1", "disc2"):
        picked[name].write_text("made-up disc\n", encoding="utf-8")
    args = recomplauncher_manifest.build_manifest(project, "Probe", "o/x")["prepare"]["args"]
    for name, path in picked.items():
        args = [a.replace("{input:%s}" % name, str(path)) for a in args]
    exe = project / host_exe.name
    shutil.copy2(host_exe, exe)
    called = project / "cli-args.txt"
    env = host_environment(tmp / "sandbox manifest")
    env.update(PSXRECOMP_PROJECT_ROOT=str(project), RETCOMM_PYTHON=sys.executable,
               PREPARE_CLI_OUT=str(called))
    failures = 0
    for built in (False, True):
        called.write_text("", encoding="utf-8")
        if built:
            (project / "build-release" / "prepare-built.txt").write_text(
                "1.0|%s|%s\n" % (picked["disc1"], picked["disc2"]), encoding="utf-8")
        run = subprocess.run([str(exe)] + args, capture_output=True, text=True, encoding="utf-8",
                             errors="replace", env=env, cwd=str(project), timeout=120)
        cli = called.read_text(encoding="utf-8").splitlines()
        if built:
            ok = run.returncode == 0 and "Already built" in run.stdout and not cli
        else:
            ok = cli[:1] == ["generate"] and "wrong-input" not in run.stdout
        print("%s: a two-disc game with the manifest's arguments: %s"
              % ("ok" if ok else "FAIL", "already built" if built else "builds"))
        if not ok:
            print("  exit %d, cli %r\n%s\n%s"
                  % (run.returncode, cli, run.stdout[-800:], run.stderr[-800:]))
            failures += 1
    return failures


def main() -> int:
    ui = find_recomp_ui()
    if ui is None:
        print("SKIP: recomp-ui not found (set RECOMP_UI_ROOT)")
        return SKIPPED
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if cc is None:
        print("SKIP: no C compiler on PATH")
        return SKIPPED
    suffix = ".exe" if os.name == "nt" else ""

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp).resolve()
        (tmp / "host.c").write_text(SETUP_HOST, encoding="utf-8")
        host_exe = tmp / ("setup-host" + suffix)
        build = subprocess.run(
            [cc, "-std=gnu11", "-o", str(host_exe), str(tmp / "host.c"),
             str(ROOT / "runtime/src/start_refusal.c"), "-DPSX_HAS_SETUP_WIZARD=1",
             '-DPSX_SETUP_BIOS_STEMS="OpenBIOS|SCPH5552"',
             '-DPSX_SETUP_FRAMEWORK_REL="psxrecomp"',
             "-I", str(ROOT / "host"), "-I", str(ROOT / "runtime" / "include"),
             "-I", str(ui / "src"), "-I", str(ui / "src" / "common")],
            capture_output=True, text=True, encoding="utf-8", errors="replace")
        if build.returncode != 0:
            print("FAIL: could not build the setup host\n%s" % build.stderr[-2000:])
            return 1
        disc = tmp / "disc.cue"
        disc.write_text("made-up disc\n", encoding="utf-8")
        bios = tmp / "my dumps" / "bios.bin"   # not where the host looks by itself
        bios.parent.mkdir()
        bios.write_bytes(BIOS)

        # (what, VERSION, retail code generated, --bios given, goes on to build)
        cases = [
            ("built for this version from this disc", "1.0", True, False, False),
            ("built with this BIOS, given again", "1.0", True, True, False),
            ("built on OpenBIOS, no BIOS given", "1.0", False, False, False),
            ("built on OpenBIOS, a BIOS given now", "1.0", False, True, True),
            ("no VERSION file", None, True, False, True),
        ]
        failures = 0
        for index, (what, version, retail, give_bios, builds) in enumerate(cases):
            project = tmp / f"case {index}"
            make_project(project, "psxrecomp")
            generated = project / "psxrecomp" / "generated"
            if not retail:
                for name in ("SCPH5552_dispatch.c", "SCPH5552_full.c"):
                    (generated / name).unlink()
            (generated / "OpenBIOS_dispatch.c").write_text(
                "const PsxBiosBackend OpenBIOS_psx_bios_backend = {};\n", encoding="utf-8")
            (generated / "OpenBIOS_full.c").write_text("", encoding="utf-8")
            (project / "psxrecomp" / "psxrecomp_cli.py").write_text(CLI, encoding="utf-8")
            (project / "build-release" / ("Probe" + suffix)).write_bytes(b"")
            if version:
                (project / "VERSION").write_text(version + "\n", encoding="utf-8")
            stamp = project / "build-release" / "prepare-built.txt"
            stamp.write_text("%s|%s\n" % (version or "", disc), encoding="utf-8")
            exe = project / host_exe.name   # it keeps its settings beside itself
            shutil.copy2(host_exe, exe)
            called = project / "cli-args.txt"
            env = host_environment(tmp / f"sandbox {index}")
            env.update(PSXRECOMP_PROJECT_ROOT=str(project), RETCOMM_PYTHON=sys.executable,
                       PREPARE_CLI_OUT=str(called))
            args = ["--prepare", "--disc", str(disc)] + (["--bios", str(bios)] if give_bios else [])
            run = subprocess.run([str(exe)] + args, capture_output=True, text=True,
                                 encoding="utf-8", errors="replace", env=env, cwd=str(project),
                                 timeout=120)
            cli = called.read_text(encoding="utf-8").splitlines() if called.is_file() else []
            if builds:
                ok = (cli[:1] == ["generate"] and "Already built" not in run.stdout
                      and not stamp.exists() and ("--bios" in cli) == give_bios)
            else:
                ok = run.returncode == 0 and "Already built" in run.stdout and not cli
            print("%s: %s: %s" % ("ok" if ok else "FAIL", what,
                                  "builds" if builds else "already built"))
            if not ok:
                print("  exit %d, cli %r\n%s\n%s"
                      % (run.returncode, cli, run.stdout[-800:], run.stderr[-800:]))
                failures += 1
        failures += missing_discs(tmp, host_exe, disc)
        failures += set_from_the_manifest(tmp, host_exe, bios)
        if failures:
            return 1
    print("PASS: --prepare builds when it has to")
    return 0


if __name__ == "__main__":
    sys.exit(main())
