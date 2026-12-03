"""Keep the v5.5.2 pitch-linear R8 sampler fix across regeneration."""
import hashlib
from pathlib import Path

from prepare import EXEFS, MAIN_BUILD

ROOT = Path(__file__).resolve().parent
NSO_SHA256 = 'fa0d9738e319a1fb02280118e243e007394651515a18fb6d3cd0d40af312916d'
FUNCTION = 'main_00112A60'
OLD = '    c.x[22] = uint32_t(uint32_t(uint32_t(c.x[8])) << 2); // lsl w22, w8, #2\n'
HOOK = ('    { uint32_t stride = nx::ld<uint32_t>(c.x[1] + 0x4cull); '
        'c.x[22] = stride ? uint32_t(uint32_t(c.x[9]) + uint32_t(uint32_t(c.x[10]) * stride)) '
        ': uint32_t(uint32_t(c.x[8]) << 2); } // v552-r8-pitch-byte-offset\n')


def verify_source(raw):
    if (raw[0x40:0x60].hex() != MAIN_BUILD or
            hashlib.sha256(raw).hexdigest() != NSO_SHA256):
        raise ValueError('R8 sampler fix requires the verified USA v5.5.2 main NSO')


def patch_text(text):
    begin = text.index(f'void {FUNCTION}(')
    end = text.find('\nvoid ', begin + 1)
    if end == -1:
        end = len(text)
    body = text[begin:end]
    split = body.index('L_112B58:;')
    r8_branch, later_branches = body[:split], body[split:]
    marked = body.count('v552-r8-pitch-byte-offset')
    if marked:
        if (marked != 1 or r8_branch.count(HOOK) != 1 or OLD in r8_branch or
                later_branches.count(OLD) != 1):
            raise ValueError('Partial or altered R8 sampler patch; refusing to change generated code')
        return text
    if r8_branch.count(OLD) != 1 or later_branches.count(OLD) != 1:
        raise ValueError('R8 sampler instruction anchor changed; refusing to patch generated code')
    patched = r8_branch.replace(OLD, HOOK, 1) + later_branches
    return text[:begin] + patched + text[end:]


def apply():
    verify_source((EXEFS / 'main').read_bytes())
    target = ROOT / 'gen/main/code_022.cpp'
    before = target.read_text()
    after = patch_text(before)
    if before != after:
        target.write_text(after)
        print('Applied verified v5.5.2 pitch-linear R8 sampler fix', flush=True)


if __name__ == '__main__':
    apply()
