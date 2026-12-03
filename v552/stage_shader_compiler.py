"""Stage the existing native translator/validator only in the isolated dev copy."""
import hashlib
import json
from pathlib import Path
import shutil

SOURCE = Path('/home/hexa/sp2port/private/build/spirv_harness/bin/Release/net10.0')
DEST = Path('/mnt/c/sp2stage/sp2-v552-dev/private/shader-compiler')
VALIDATOR = Path('/mnt/c/VulkanSDK/1.4.363.1/Bin/spirv-val.exe')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    for p in (DEST.parent, *DEST.parent.parents):
        if p.is_symlink():
            raise RuntimeError(f'Refusing linked destination ancestor: {p}')
    # The destination is deliberately exclusive: do not update an unknown tool
    # bundle or tools that a running background compiler could already be using.
    DEST.mkdir()
    files = sorted(SOURCE.glob('*.dll')) + [SOURCE / 'spirv_harness.deps.json',
                                         SOURCE / 'spirv_harness.runtimeconfig.json', VALIDATOR]
    records = []
    for src in files:
        dst = DEST / src.name
        if dst.exists():
            raise RuntimeError(f'Refusing overwrite: {dst}')
        digest = sha(src)
        shutil.copyfile(src, dst)
        if sha(dst) != digest:
            raise RuntimeError(f'Copy verification failed: {dst}')
        records.append({'name': src.name, 'source': str(src), 'sha256': digest,
                        'bytes': dst.stat().st_size})
    with (DEST / 'bundle.json').open('x') as f:
        json.dump({'files': records, 'requires': 'Installed Windows .NET 10 runtime',
                   'game_launched': False}, f, indent=2)
    print(f'Staged and hash-verified {len(records)} native compiler files in {DEST}')


if __name__ == '__main__':
    main()
