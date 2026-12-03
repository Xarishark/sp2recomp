"""Prepare only the v5.5.2 modules; never use the active v1.0.0 data root."""
import hashlib
import json
import os
from pathlib import Path
import struct

from recomp import nso

ROOT = Path(__file__).resolve().parent
EXEFS = Path(os.environ.get('SP2_V552_EXEFS', str(ROOT / 'private/extract/exefs')))
DATA = Path(os.environ.get('SP2_V552_DATA', str(ROOT / 'private')))
MAIN_BUILD = '592c7051a4e620563d0296096d8f0ac500000000000000000000000000000000'


def prepare():
    manifest = {}
    for name, base in (('main', 0x4000000000), ('sdk', 0x4010000000)):
        source = EXEFS / name
        raw = source.read_bytes()
        if name == 'main' and raw[0x40:0x60].hex() != MAIN_BUILD:
            raise ValueError('Expected the extracted USA v5.5.2 main')
        module = nso.load(str(source), name)
        for i in range(3):
            _, offset, size = struct.unpack_from('<III', raw, 0x10 + i * 16)
            actual = hashlib.sha256(module.image[offset:offset + size]).digest()
            if actual != raw[0xa0 + i * 32:0xc0 + i * 32]:
                raise ValueError(f'{name}: segment {i} hash mismatch')
        target = DATA / 'analysis' / (name + '.bin')
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists() and target.read_bytes() != module.image:
            raise ValueError(f'Refusing to replace a different image: {target}')
        target.write_bytes(module.image)
        manifest[name] = {
            'build_id': raw[0x40:0x60].hex(),
            'nso_sha256': hashlib.sha256(raw).hexdigest(),
            'image_sha256': hashlib.sha256(module.image).hexdigest(),
            'image_size': len(module.image),
            'base': hex(base),
            'bss': module.bss,
            'symbols': len(module.symbols),
            'relocations': len(module.relocs),
        }
        print(name, manifest[name], flush=True)
    (DATA.parent / 'modules.json').write_text(json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    prepare()
