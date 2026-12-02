#!/usr/bin/env python3

import argparse
from pathlib import Path
import re
import struct
import subprocess


LAYOUTS = {
    8: (34, 29, 288, 264, 8, 37, 38, ((256, 70),)),
    183: (32, 31, 280, 544, 16, 32, 34, ((512, 66), (520, 67))),
    243: (32, 2, 264, 264, 8, 32, 33, ((256, 68),)),
    258: (32, 3, 264, 272, 8, 33, 35, ((264, 75),)),
}


def read_registers(core):
    if core[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', core, 16)[0] != 4:
        raise ValueError('expected a little-endian ELF64 core')
    machine = struct.unpack_from('<H', core, 18)[0]
    pc, sp, general_size, float_size, fp_width, gdb_pc, gdb_fp, controls = LAYOUTS[machine]
    phoff = struct.unpack_from('<Q', core, 32)[0]
    entsize, count = struct.unpack_from('<HH', core, 54)
    results = {}
    for ix in range(count):
        kind, _, offset, _, _, size = struct.unpack_from('<IIQQQQ', core,
                                                           phoff + ix * entsize)
        if kind != 4:
            continue
        notes = memoryview(core)[offset:offset + size]
        cursor = 0
        while cursor < len(notes):
            names, desc, tag = struct.unpack_from('<III', notes, cursor)
            cursor += 12
            owner = notes[cursor:cursor + names]
            cursor += (names + 3) & ~3
            status = notes[cursor:cursor + desc]
            cursor += (desc + 3) & ~3
            if tag != 16 or owner != b'CORE\0':
                continue
            if len(status) != 24 + general_size + float_size:
                raise ValueError('unexpected Hurd thread status size')
            thread = struct.unpack_from('<I', status, 4)[0]
            if thread in results:
                raise ValueError(f'duplicate Hurd thread ID {thread}')
            fp_state = status[24 + general_size:]
            results[thread] = (
                struct.unpack_from('<Q', status, 24 + pc * 8)[0],
                struct.unpack_from('<Q', status, 24 + sp * 8)[0],
                *(int.from_bytes(fp_state[offset:offset + fp_width], 'little')
                  for offset in range(0, 32 * fp_width, fp_width)),
                *(struct.unpack_from('<I', fp_state, offset)[0] for offset, _ in controls),
            )
    if len(results) < 2 or len({state[1] for state in results.values()}) < 2:
        raise ValueError('expected a multithreaded Hurd core with separate stacks')
    return sorted(results.values()), (gdb_pc, sp, *range(gdb_fp, gdb_fp + 32),
                                      *(number for _, number in controls))


def gdb_registers(output, registers):
    results = []
    for table in re.split(r'^Name\s+Nr\s+Rel\s+Offset\s+Size\s+Type\s+Raw value\s*$',
                          output, flags=re.MULTILINE)[1:]:
        values = {int(number): int(raw, 16) for number, raw in re.findall(
            r'^\S+\s+(\d+)\s+\S+\s+\S+\s+\d+\s+\S+\s+0x([0-9a-f]+)\s*$',
            table, re.MULTILINE)}
        if any(number not in values for number in registers):
            raise ValueError('missing raw register values in GDB output')
        results.append(tuple(values[number] for number in registers))
    return sorted(results)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('gdb')
    parser.add_argument('core', type=Path)
    parser.add_argument('executable', nargs='?')
    args = parser.parse_args()
    expected, registers = read_registers(args.core.read_bytes())
    command = [args.gdb, '-nx', '-batch', '-iex', 'set debuginfod enabled off']
    for executable in (None, args.executable) if args.executable else (None,):
        result = subprocess.run(
            command + (['-se', executable] if executable else [])
            + ['-c', str(args.core), '-ex', 'thread apply all -q maintenance print raw-registers'],
            check=True, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        actual = gdb_registers(result.stdout, registers)
        if actual != expected or 'SIGABRT' not in result.stdout:
            raise SystemExit('GDB did not report SIGABRT and the expected register values')
        print(f'{args.core}: {len(actual)} threads match PC, SP and FP registers'
              f' ({"with" if executable else "without"} executable)')


if __name__ == '__main__':
    main()
