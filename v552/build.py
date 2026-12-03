"""Build the isolated two-module v5.5.2 port with LLVM-MinGW."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parent
CXX = Path.home() / 'llvm-mingw/bin/x86_64-w64-mingw32-clang++'
OUT = ROOT / 'obj-win'
FLAGS = ['-std=c++20', '-O1', '-w', '-DVK_USE_PLATFORM_WIN32_KHR',
         '-D_WIN32_WINNT=0x0A00', '-DWINVER=0x0A00',
         '-Iruntime/include', '-Iruntime/src', f'-I{Path.home()}/vkheaders/include']


def source_flags(src):
    # Native renderer hot paths benefit from normal release optimization. Keep
    # generated guest code and other runtime units at the memory-bounded -O1.
    renderer = src.parent == Path('runtime/src/nvn')
    return ['-O2' if renderer and flag == '-O1' else flag for flag in FLAGS]


def compile_one(src):
    obj = OUT / src.with_suffix('.o')
    dep = obj.with_suffix('.d')
    stamp = obj.with_suffix('.command.json')
    log = obj.with_suffix('.log')
    args = [str(CXX), *source_flags(src), '-MMD', '-MF', str(dep), '-c', str(src), '-o', str(obj)]
    if obj.exists() and dep.exists() and stamp.exists():
        dependencies = dep.read_text().replace('\\\n', '').split(':', 1)[1].split()
        if (json.loads(stamp.read_text()) == args and
                all((ROOT / p).exists() and (ROOT / p).stat().st_mtime_ns <= obj.stat().st_mtime_ns
                    for p in dependencies)):
            return
    obj.parent.mkdir(parents=True, exist_ok=True)
    with log.open('w') as stream:
        result = subprocess.run(args, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        obj.unlink(missing_ok=True)
        raise RuntimeError(f'{src}: {log.read_text()[:3000]}')
    stamp.write_text(json.dumps(args))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--jobs', type=int, default=2)
    parser.add_argument('--modules-only', action='store_true')
    opts = parser.parse_args()
    if opts.jobs < 1:
        parser.error('--jobs must be positive')
    from patch_tutorial_skip import apply
    apply()
    from patch_resolution import apply as apply_resolution
    apply_resolution()
    sources = sorted(p.relative_to(ROOT) for name in ('main', 'sdk')
                     for p in (ROOT / 'gen' / name).glob('*.cpp'))
    if not sources:
        raise SystemExit('Run generate.py first')
    if not opts.modules_only:
        # The old OS foundation supplies missing v1 imports using v1 layouts. The
        # v5.5.2 SDK implements those functions itself; use it, not that shim.
        excluded = {'hle_os', 'platform_linux', 'platform_mac', 'memguard_mac', 'memguard_android'}
        sources += sorted(p.relative_to(ROOT) for p in (ROOT / 'runtime/src').rglob('*.cpp')
                          if p.stem not in excluded and not p.stem.startswith('platform_android'))
    print(f'Building {len(sources)} units, {opts.jobs} compiler processes', flush=True)
    failures = []
    with ThreadPoolExecutor(max_workers=opts.jobs) as pool:
        futures = {pool.submit(compile_one, src): src for src in sources}
        for count, future in enumerate(as_completed(futures), 1):
            try:
                future.result()
            except Exception as error:
                failures.append(str(error))
                print(error, flush=True)
            if count % 50 == 0 or count == len(sources):
                print(f'{count}/{len(sources)}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} compilation failures; see obj-win/**/*.log')
    if opts.modules_only:
        return
    objects = [str(OUT / src.with_suffix('.o')) for src in sources]
    response = OUT / 'link.rsp'
    response.write_text('\n'.join(objects))
    args = [str(CXX), '-o', str(ROOT / 'sp2-v552.exe'), f'@{response}',
            '-lxaudio2_8', '-lxinput', '-ldbghelp', '-lole32', '-loleaut32', '-luuid',
            '-luser32', '-lgdi32', '-lshell32', '-lshlwapi', '-ladvapi32', '-lws2_32',
            '-lwinmm', '-lversion', '-static']
    with (OUT / 'link.log').open('w') as stream:
        subprocess.run(args, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT, check=True)
    print(f'Built {ROOT / "sp2-v552.exe"}', flush=True)


if __name__ == '__main__':
    main()
