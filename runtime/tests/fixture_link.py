"""Link production runtime modules into a focused C fixture.

build_and_run() compiles the named runtime/src modules and the fixture, then
links them. Missing function seams become stubs that call abort(). Known
runtime data requires typed fixture definitions, because nm's undefined
records do not distinguish variables from functions. Unexpected calls fail
loudly rather than returning a fabricated value.
GNU toolchains only (nm, GNU ld diagnostics).
"""
import os
import re
import subprocess
from pathlib import Path

SYMBOL = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
# GNU ld: multiple definition of `sym'; ld.lld: duplicate symbol: sym (PS1B-589).
MULTIPLE = re.compile(r"(?:multiple definition of [`']|duplicate symbol: )([^`'\s]+)")
UNDEFINED = re.compile(r"(?:undefined reference to [`']|undefined symbol: )([^`'\s]+)")
DATA_SEAMS = {
    'g_psx_gcs_recip_q16', 'g_psx_gcs_frac', 'g_psx_mod_immediate_live',
    'g_psx_func_override_hook', 'g_psx_mod_instruction_hooks',
    'g_psx_mod_function_entry_hooks',
    'g_source_gpu_runtime_enabled', 'g_dma_cpu_read_wait', 'g_psx_cyc_local_acc', 'g_psx_cyc_batch', 'g_psx_cyc_batch_limit',
    'g_psx_cpu_step_boundary_callback',
    'g_psx_cycle_fast_limit', 'g_psx_device_gen',
    'g_psx_guest_time_frozen', 'g_psx_render_pass_active', 'g_psx_savestate_pending',
    'g_scene_capture_on', 'g_surface_materials_active',
}

# A stub would silently override a symbol the C library would otherwise
# provide from an archive or shared object, so anything libc, the CRT or the
# compiler runtime defines is never stubbed.
LIBRARY_CANDIDATES = ["libc.a", "libm.a", "libgcc.a", "libmingw32.a",
                      "libmingwex.a", "libmsvcrt.a", "libucrt.a",
                      "libkernel32.a"]
ISO_C_FALLBACK = {
    "abort", "atexit", "atoi", "atol", "calloc", "exit", "fclose", "ferror",
    "fflush", "fopen", "fprintf", "fputc", "fputs", "fread", "free", "fwrite",
    "getenv", "longjmp", "malloc", "memcpy", "memmove", "memset", "printf",
    "putchar", "puts", "qsort", "realloc", "setjmp", "snprintf", "sprintf",
    "sscanf", "strcat", "strchr", "strcmp", "strcpy", "strlen", "strncat",
    "strncmp", "strncpy", "strstr", "strtol", "strtoll", "strtoul",
    "strtoull", "time", "vfprintf", "vsnprintf",
}


def _run(args, **kwargs):
    return subprocess.run(args, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", **kwargs)


def library_symbols(cc):
    provided = set(ISO_C_FALLBACK)
    for name in LIBRARY_CANDIDATES:
        out = _run([cc, "-print-file-name=" + name]).stdout.strip()
        if not out or not os.path.exists(out):
            continue
        for line in _run(["nm", out]).stdout.splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[-2] != "U" and SYMBOL.match(parts[-1]):
                provided.add(parts[-1])
    return provided


def nm_symbols(objs):
    defined, undefined = set(), set()
    for obj in objs:
        for line in _run(["nm", str(obj)]).stdout.splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            sym, typ = parts[-1], parts[-2]
            if not SYMBOL.match(sym):
                continue
            (undefined if typ == "U" else defined).add(sym)
    return defined, undefined


def write_stubs(path, symbols):
    # nm's U records do not distinguish data from functions. Known runtime
    # state needs typed fixture definitions, never executable abort stubs.
    missing_data = DATA_SEAMS.intersection(symbols)
    if missing_data:
        raise SystemExit('fixture must define runtime data explicitly: ' + ', '.join(sorted(missing_data)))
    lines = ["#include <stdlib.h>", "#include <stdio.h>",
             "/* Unrelated link seams must not execute. */"]
    lines += ['void %s(void) { fputs("unexpected fixture seam: %s\\n", stderr); exit(1); }'
              % (s, s) for s in sorted(symbols)]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def build_and_run(cc, here, src_root, opt, work, modules, test_name, defines=(), fixture_warnings=()):
    """Compile runtime/src `modules` and `test_name` at `opt`, link, run."""
    tag = opt.replace("-", "")
    include = str(src_root / "include")
    objs = []
    for src in modules:
        obj = work / (Path(src).stem + tag + ".o")
        subprocess.run([cc, "-std=c11", opt, "-w", "-I", include,
                        *["-D" + d for d in defines],
                        "-c", str(src_root / "src" / src), "-o", str(obj)],
                       check=True)
        objs.append(obj)

    stub_c = work / ("stubs" + tag + ".c")
    stub_o = work / ("stubs" + tag + ".o")

    test_o = work / ("fixture" + tag + ".o")
    # Strict C11 hides POSIX on glibc (setenv, clock_gettime) that fixtures and
    # the sources they include use; Windows spells those otherwise.
    posix = [] if os.name == "nt" else ["-D_POSIX_C_SOURCE=200809L"]
    subprocess.run([cc, "-std=c11", opt, "-Wall", "-Wextra", "-Werror", *posix,
                    *fixture_warnings, "-I", include, "-I", str(src_root / "src"), *["-D" + d for d in defines], "-c", str(here / test_name), "-o", str(test_o)],
                   check=True)
    exe = work / ("fixture" + tag + (".exe" if os.name == "nt" else ""))
    # Include fixture seams before synthesizing stubs. Besides avoiding a
    # needless duplicate-symbol link, this works with LLVM's diagnostics too.
    defined, undefined = nm_symbols(objs + [test_o])
    provided = library_symbols(cc)
    stubs = {s for s in undefined - defined - provided if not s.startswith("__")}

    for _ in range(40):
        write_stubs(stub_c, stubs)
        subprocess.run([cc, "-O0", "-w", "-c", str(stub_c), "-o", str(stub_o)],
                       check=True)
        result = _run([cc, str(test_o)] + [str(o) for o in objs] +
                      [str(stub_o), "-o", str(exe)])
        if result.returncode == 0:
            break
        changed = False
        for sym in MULTIPLE.findall(result.stderr):
            if sym in stubs:
                stubs.discard(sym)
                changed = True
        for sym in UNDEFINED.findall(result.stderr):
            if sym not in defined and sym not in provided and sym not in stubs:
                stubs.add(sym)
                changed = True
        if not changed:
            raise SystemExit("link did not converge for %s:\n%s" % (opt, result.stderr))
    else:
        raise SystemExit("link did not converge for %s" % opt)

    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PSX_")}
    run = _run([str(exe)], env=env, timeout=60)
    if run.returncode != 0:
        raise SystemExit("%s: fixture failed (rc=%d)\n%s%s"
                         % (opt, run.returncode, run.stdout, run.stderr))
    return run.stdout
