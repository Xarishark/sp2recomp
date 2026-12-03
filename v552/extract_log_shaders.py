"""Recover logged tutorial shader misses from local assets, without running the game."""
from pathlib import Path
import ctypes
import hashlib
import json
import re
import struct
import sys

import shader_containers as containers

ROOT = Path(__file__).resolve().parent
DATA = Path('/mnt/c/sp2stage/sp2-v552-dev/private')
MAGIC = re.compile(b'BNSH\x00\x00\x00\x00|BAHS')


def main():
    log_path, run = (Path(value).resolve() for value in sys.argv[1:])
    if not run.is_relative_to(ROOT / 'logs'):
        raise ValueError('Extraction output must be a new directory under this snapshot/logs')
    raw_log = log_path.read_bytes()
    requests = {}
    for shader_hash, size in re.findall(
            r'shader ([0-9a-f]{16}) \(code (0x[0-9a-f]+) bytes,.*?: no .*?\.spv',
            raw_log.decode('utf-8', errors='replace')):
        size = int(size, 16)
        if shader_hash in requests and requests[shader_hash] != size:
            raise ValueError(f'Conflicting logged code sizes: {shader_hash}')
        requests[shader_hash] = size
    if not requests:
        raise ValueError('No missing shader records in the supplied log')
    already_cached = sorted(shader_hash for shader_hash in requests
                            if (DATA / 'spirv' / f'{shader_hash}.spv').is_file())
    requests = {shader_hash: size for shader_hash, size in requests.items()
                if shader_hash not in already_cached}

    run.mkdir()
    inputs = run / 'asset-inputs'
    inputs.mkdir()
    library = ctypes.CDLL(str(ROOT / 'sp2_yaz0.so'))
    library.decode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    found = {}
    inspected = []
    rejected_assets = []

    def blob(data, source, depth=0):
        if depth > 12:
            raise ValueError(f'Excessive archive nesting: {source}')
        if data[:4] == b'Yaz0':
            size = int.from_bytes(data[4:8], 'big')
            if not 0 < size < 1 << 29:
                raise ValueError(f'Invalid Yaz0 output size: {source}')
            output = ctypes.create_string_buffer(size)
            if library.decode(data, len(data), output, size) != 0:
                raise ValueError(f'Yaz0 decoding failed: {source}')
            data = output.raw
        if data[:4] == b'SARC':
            for name, offset, size in containers.sarc_files(data, 0):
                if offset < 0 or size < 0 or offset + size > len(data):
                    raise ValueError(f'SARC member outside archive: {source}/{name}')
                blob(data[offset:offset + size], f'{source}/{name}', depth + 1)
            return
        for match in MAGIC.finditer(data):
            offset = match.start()
            if match.group() == b'BAHS' and (
                    offset + 0x20 > len(data) or
                    not 0 < containers.u32(data, offset + 4) < 1000 or
                    not 0x20 <= containers.u32(data, offset + 8) <= len(data) - offset):
                continue  # A magic-like sequence in non-container data.
            container = containers.open_blob(data, offset, len(data) - offset, source)
            for stage in containers.all_stages(container):
                if stage.hash not in requests:
                    continue
                if stage.problems or stage.code_size != requests[stage.hash]:
                    raise RuntimeError(f'Invalid matching stage {stage.id}: {stage.problems}')
                code = data[stage.code_off:stage.code_off + stage.code_size]
                control = data[stage.ctrl_off:stage.ctrl_off + stage.ctrl_size]
                if stage.hash in found:
                    if (inputs / f'code_{stage.hash}.bin').read_bytes() != code:
                        raise RuntimeError(f'Conflicting shader bytes: {stage.hash}')
                    continue
                for prefix, payload in (('code', code), ('ctrl', control)):
                    with (inputs / f'{prefix}_{stage.hash}.bin').open('xb') as target:
                        target.write(payload)
                found[stage.hash] = {
                    'stage': stage.kind, 'source': source, 'id': stage.id,
                    'code_size': len(code), 'control_size': len(control),
                    'code_sha256': hashlib.sha256(code).hexdigest(),
                    'control_sha256': hashlib.sha256(control).hexdigest(),
                }

    romfs = DATA / 'extract/romfs'
    files = sorted((romfs / 'Shader').glob('*.szs'))
    files += sorted((romfs / 'Model').glob('*Tutorial*.szs'))
    files += sorted((romfs / 'System').rglob('*.szs'))
    files += sorted(path for path in (romfs / 'Model').rglob('*.szs')
                    if path.parent != romfs / 'Model')
    files += sorted((romfs / 'Model').glob('*.szs'))
    files += sorted((romfs / 'Effect').rglob('*.szs'))
    extra = sorted((romfs / 'Pack').glob('*.pack'))
    extra += sorted((romfs / 'Layout').glob('*.szs'))
    extra += sorted((romfs / 'Etc').rglob('*.szs'))
    extra += sorted((romfs / 'Etc').rglob('*.bfres'))
    extra += sorted((romfs / 'Env').rglob('*.szs'))
    files = extra + files
    files = list(dict.fromkeys(files))
    for number, path in enumerate(files):
        data = path.read_bytes()
        source = path.relative_to(romfs).as_posix()
        inspected.append({'path': source, 'sha256': hashlib.sha256(data).hexdigest()})
        previous = len(found)
        try:
            blob(data, source)
        except (ValueError, struct.error) as error:
            rejected_assets.append({'path': source, 'error': str(error)})
            print(f'Asset could not be parsed: {source}: {error}', flush=True)
        if len(found) != previous or number % 50 == 0:
            print(f'{number + 1}/{len(files)} {source}: recovered {len(found)}/{len(requests)} logged stages', flush=True)
        if len(found) == len(requests):
            break
    missing = sorted(set(requests) - set(found))
    manifest = {
        'log': str(log_path), 'log_sha256': hashlib.sha256(raw_log).hexdigest(),
        'requests': requests, 'found': found, 'missing': missing, 'assets': inspected,
        'already_cached': already_cached,
        'rejected_assets': rejected_assets,
        'game_launched': False,
    }
    (run / 'asset-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    if missing:
        raise SystemExit(f'Not recovered from the inspected assets: {", ".join(missing)}')
    print(f'PASS: recovered and validated all {len(found)} logged shader blocks; no game execution')


if __name__ == '__main__':
    main()
