#!/usr/bin/env python3
"""Cross-builds xreal_plex for the XREAL One Pro (aarch64, glibc 2.25).

Same scheme as xreal-launcher: the linker sees generated stub libraries (GLIBC_2.17
versions) instead of the target sysroot, so the binary runs on the device's old glibc.
The stubs are generated from the objects' undefined symbols.
"""
import argparse
import subprocess
import time
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SOURCES = ['main.c', 'plex.c', 'ui.c', 'osd.c', 'keys.c']
KBD = ROOT / 'third_party/xreal-kbd'   # the shared keyboard (git submodule davnozdu/xreal-kbd)
LIBDL = {'dlopen', 'dlsym', 'dlerror', 'dlclose', 'dlvsym'}
LIBM = {'pow', 'powf', 'ldexp', 'floor', 'floorf', 'ceil', 'ceilf', 'sqrt', 'sqrtf', 'exp', 'expf',
        'log', 'logf', 'fmod', 'fmodf', 'cos', 'cosf', 'sin', 'sinf', 'atan2', 'atan2f', 'frexp'}
DATA = {'stdout', 'stderr', 'stdin'}

CRT_START = r"""
extern int main(int argc, char **argv);
extern int __libc_start_main(int (*m)(int, char **), int argc, char **argv,
                             void (*init)(void), void (*fini)(void),
                             void (*rtld_fini)(void), void *stack_end);
__attribute__((naked)) void _start(void) {
    __asm__ volatile(
        "mov x29, #0\n" "mov x30, #0\n" "ldr x1, [sp]\n" "add x2, sp, #8\n"
        "adrp x0, main\n" "add x0, x0, :lo12:main\n"
        "mov x3, #0\n" "mov x4, #0\n" "mov x5, #0\n" "mov x6, sp\n"
        "b __libc_start_main\n");
}
"""

BEARSSL = ROOT / 'third_party/bearssl'
COMMON = ['--target=aarch64-linux-gnu', '-std=gnu17', '-O2', '-mcpu=cortex-a53', '-mfix-cortex-a53-835769',
          '-fno-stack-protector', f'-I{BEARSSL}/inc',
          # getentropy() is GLIBC_2.25; the stubs version everything as 2.17 -> /dev/urandom
          '-DBR_USE_GETENTROPY=0', '-DBR_USE_URANDOM=1']
CFLAGS = COMMON + [f'-I{ROOT}/src', f'-I{ROOT}/third_party/xreal-kbd', '-Wall', '-Wextra', '-Werror', f'-DBUILD_EPOCH={int(time.time())}LL']
BEARSSL_FLAGS = COMMON + [f'-I{BEARSSL}/src', '-w']


def make_stub(clang, out_dir, soname, symbols):
    stem = out_dir / soname.replace('.', '_')
    body = ''.join(f'void *{s};\n' if s in DATA else f'void {s}(void) {{}}\n' for s in sorted(symbols))
    stem.with_suffix('.c').write_text(body or 'void __xreal_unused(void) {}\n')
    names = ' '.join(f'{s};' for s in sorted(symbols)) or '__xreal_unused;'
    stem.with_suffix('.map').write_text(f'GLIBC_2.17 {{ global: {names} local: *; }};\n')
    subprocess.run([clang, '--target=aarch64-linux-gnu', '-shared', '-nostdlib', '-fPIC', '-fno-builtin', '-w',
                    '-fuse-ld=lld', str(stem.with_suffix('.c')), f'-Wl,-soname,{soname}',
                    f'-Wl,--version-script,{stem.with_suffix(".map")}', '-o', str(out_dir / soname)], check=True)


def link(clang, nm, td, objects, output, extra=()):
    defined, undefined = set(), set()
    for obj in objects:
        for line in subprocess.run([nm, str(obj)], check=True, capture_output=True,
                                   text=True).stdout.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == 'U':
                undefined.add(parts[1])
            elif len(parts) == 3:
                defined.add(parts[2])
    need = undefined - defined
    print('imports:', ' '.join(sorted(need)))
    if 'getentropy' in need:
        raise SystemExit('getentropy needs GLIBC_2.25')
    stubs = td / f'stubs-{output.name}'
    stubs.mkdir()
    libs = {
        'libdl.so.2': {s for s in need if s in LIBDL},
        'libm.so.6': {s for s in need if s in LIBM},
    }
    libs['libc.so.6'] = need - libs['libdl.so.2'] - libs['libm.so.6']
    for soname, syms in libs.items():
        make_stub(clang, stubs, soname, syms)

    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([clang, '--target=aarch64-linux-gnu', '-nostdlib', '-fuse-ld=lld',
                    '-Wl,--fix-cortex-a53-843419',
                    '-Wl,--dynamic-linker,/lib/ld-linux-aarch64.so.1',
                    '-Wl,--disable-new-dtags,-rpath,/lib:/usr/lib', '-Wl,--no-undefined', *extra,
                    *map(str, objects), '-L', str(stubs), *[f'-l:{s}' for s in libs], '-o', str(output)],
                   check=True)
    print(f'Built {output} ({output.stat().st_size} bytes)')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--clang', default='clang')
    p.add_argument('--nm', default='llvm-nm')
    p.add_argument('--sysroot', default='/usr/aarch64-linux-gnu')
    p.add_argument('--output', type=Path, default=ROOT / 'dist/xreal_plex')
    args = p.parse_args()

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        crt = td / 'crt_start.c'
        crt.write_text(CRT_START)
        objects = []
        jobs = [(src, CFLAGS) for src in [crt] + [ROOT / 'src' / s for s in SOURCES] + [KBD / 'kbd.c']]
        if not (KBD / 'kbd.c').exists():
            raise SystemExit('third_party/xreal-kbd is empty: git submodule update --init')
        jobs += [(src, BEARSSL_FLAGS) for src in sorted((BEARSSL / 'src').rglob('*.c'))]
        jobs += [(ROOT / 'src/jpegd.c', CFLAGS)]
        procs = []
        for i, (src, flags) in enumerate(jobs):
            obj = td / f'{i:03d}_{Path(src).stem}.o'
            procs.append(subprocess.Popen([args.clang, *flags, '-isystem', f'{args.sysroot}/include', '-c',
                                           str(src), '-o', str(obj)]))
            objects.append(obj)
            if len(procs) >= 8:
                if procs.pop(0).wait() != 0:
                    raise SystemExit('compile failed')
        for proc in procs:
            if proc.wait() != 0:
                raise SystemExit('compile failed')

        # objects[0] is the start code, the last one the JPEG helper
        link(args.clang, args.nm, td, objects[:-1], args.output)
        link(args.clang, args.nm, td, [objects[0], objects[-1]], args.output.parent / 'xreal_jpegd',
             ['-Wl,--export-dynamic-symbol=dlsym'])


if __name__ == '__main__':
    main()
