"""Keep the v5.5.2 development tutorial hooks across regeneration; reject other builds."""
import hashlib
from pathlib import Path

from prepare import EXEFS, MAIN_BUILD

ROOT = Path(__file__).resolve().parent
NSO_SHA256 = 'fa0d9738e319a1fb02280118e243e007394651515a18fb6d3cd0d40af312916d'
INCLUDE = '#include <nx/tutorial_skip.h>\n'
HOOKS = (
    ('main_012664E4',
     '    { uint64_t a = c.x[8] + 0x6e9ull; c.x[9] = uint32_t(nx::ld<uint8_t>(a)); } // ldrb w9, [x8, #0x6e9]\n',
     '    nx::tutorial_skip_tick(nx::TutorialPhase::Aim, c.x[19], c.x[8]); // v552-tutorial-skip: aim\n'),
    ('main_01266688',
     '    { uint64_t a = c.x[8] + 0x6e9ull; c.x[8] = uint32_t(nx::ld<uint8_t>(a)); } // ldrb w8, [x8, #0x6e9]\n',
     '    nx::tutorial_skip_tick(nx::TutorialPhase::Shot, c.x[19], c.x[8]); // v552-tutorial-skip: shot\n'),
    ('main_01266774',
     'L_12667A4:;\n',
     '    nx::tutorial_skip_tick(nx::TutorialPhase::Move, c.x[19], c.x[21]); // v552-tutorial-skip: move\n'),
)


def verify_source(raw):
    if raw[0x40:0x60].hex() != MAIN_BUILD or hashlib.sha256(raw).hexdigest() != NSO_SHA256:
        raise ValueError('Tutorial hooks require the verified USA v5.5.2 main NSO')


def patch_text(text):
    markers = text.count('v552-tutorial-skip:')
    if markers not in (0, len(HOOKS)) or text.count(INCLUDE) != bool(markers):
        raise ValueError('Partial or duplicate tutorial patch; refusing to change generated code')
    result = text
    for function, anchor, hook in HOOKS:
        begin = result.index(f'void {function}(')
        end = result.find('\nvoid ', begin + 1)
        if end == -1:
            end = len(result)
        body = result[begin:end]
        if body.count(anchor) != 1:
            raise ValueError(f'{function}: generated instruction anchor changed')
        if markers:
            if body.count(hook + anchor) != 1:
                raise ValueError(f'{function}: tutorial hook moved or changed')
        else:
            body = body.replace(anchor, hook + anchor, 1)
            result = result[:begin] + body + result[end:]
    if not markers:
        if result.count('#include "funcs.h"\n') != 1:
            raise ValueError('Generated include anchor changed')
        result = result.replace('#include "funcs.h"\n', '#include "funcs.h"\n' + INCLUDE, 1)
    return result


def apply():
    verify_source((EXEFS / 'main').read_bytes())
    target = ROOT / 'gen/main/code_380.cpp'
    before = target.read_text()
    after = patch_text(before)
    if before != after:
        target.write_text(after)
        print('Applied verified v5.5.2 tutorial goal hooks', flush=True)


if __name__ == '__main__':
    apply()
