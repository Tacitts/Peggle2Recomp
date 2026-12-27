"""Generate a Peggle 2 (XBLA / Peggle2Recomp) PROFILE save with everything unlocked.

Save layout (little-endian, 1054 bytes), worked out from real saves + LEVELS.JSON:
  0x000..0x033  header / options (copied from a real save)
  0x034  u32    stage record count (120 = 6 areas x (10 levels + 10 trials))
  0x038  120 x { u32 flags, u32 best score }, in LEVELS.JSON stage order
         flags: 0x02 completed, 0x08 100% clear, 0x10 ace score, 0x20 level objective
  0x3F8..0x41C  misc + lifetime stats (packed, copied)
  0x41D  u8     optional objectives completed (3 per level -> 180)

Usage:
  python tools/make_unlocked_save.py <template_DATA> <levels.json> <output_DATA>

Where:
  <template_DATA> is an existing 1054-byte PROFILE/DATA save file.
  <levels.json>   is LEVELS.JSON extracted from the game's main.rsb.
  <output_DATA>   is the destination path (e.g. userdata/content/00000001/PROFILE/DATA).
"""
import argparse
import json
import os
import re
import struct


COMPLETED, FULL_CLEAR, ACE, OBJECTIVE = 0x02, 0x08, 0x10, 0x20


def main() -> None:
    parser = argparse.ArgumentParser(description='Generate a 100%-unlocked Peggle 2 PROFILE/DATA save.')
    parser.add_argument('template', help='Path to an existing 1054-byte PROFILE/DATA save file')
    parser.add_argument('levels', help='Path to LEVELS.JSON extracted from main.rsb')
    parser.add_argument('output', help='Destination path for the unlocked PROFILE/DATA save')
    args = parser.parse_args()

    with open(args.levels, 'rb') as f:
        raw = f.read().decode('latin1')
    levels = json.loads(re.sub(r',(\s*[}\]])', r'\1', raw))

    stages = []
    for area in levels['stories']['STORY_NAME_ADVENTURE']['areas'].values():
        for name, st in area['stages'].items():
            stages.append((name, st['level']))
    if len(stages) != 120:
        raise SystemExit(f'expected 120 stages in levels.json, got {len(stages)}')

    with open(args.template, 'rb') as f:
        data = bytearray(f.read())
    if len(data) != 0x41E or struct.unpack_from('<I', data, 0x34)[0] != 120:
        raise SystemExit('unexpected template PROFILE/DATA format (expected 1054 bytes, 120 stages)')

    objectives = 0
    for i, (_, lvl) in enumerate(stages):
        if 'aceScore' in lvl:  # adventure level
            flags = COMPLETED | FULL_CLEAR | ACE | OBJECTIVE
            score = lvl['aceScore'] + 100000
            objectives += 3
        else:  # trial
            flags = COMPLETED
            score = 100000
        struct.pack_into('<II', data, 0x38 + i * 8, flags, score)
    data[0x41D] = objectives

    out_dir = os.path.dirname(os.path.abspath(args.output))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(args.output, 'wb') as f:
        f.write(data)
    print(f'wrote {args.output} ({len(data)} bytes; {len(stages)} stages, {objectives} objectives)')


if __name__ == '__main__':
    main()
