"""Generate short progressive MPEG-2 Main Profile elementary streams."""
from pathlib import Path
import re
import subprocess
import sys


def matrix_update():
    # quant_matrix_extension with both matrices in scan order and no
    # separate chroma matrices. The two load flags straddle the first table.
    bits = '0011' + '1' + ''.join(f'{8 + i:08b}' for i in range(64))
    bits += '1' + ''.join(f'{40 - i % 24:08b}' for i in range(64)) + '00'
    return b'\x00\x00\x01\xb5' + int(bits, 2).to_bytes(129, 'big')


def encode(directory, name, *options, alternate=False, update=False):
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-f', 'lavfi',
           '-i', 'testsrc2=size=640x360:rate=30', '-frames:v', '12', '-an',
           '-c:v', 'mpeg2video', '-threads', '1', '-pix_fmt', 'yuv420p',
           '-g', '12', '-bf', '2', '-q:v', '4', *options, '-f', 'mpeg2video', '-']
    data = bytearray(subprocess.check_output(cmd))
    # Offsets point at the extension id after the start code.
    pictures = [m.end() for m in re.finditer(rb'\x00\x00\x01\xb5(?=[\x80-\x8f])', data)]
    if len(pictures) != 12 or any(not data[p + 4] & 0x80 for p in pictures):
        raise ValueError(f'{name}: expected 12 progressive pictures')
    if alternate:
        # FFmpeg's -alternate_scan also enables interlaced macroblock syntax.
        # Reinterpret the existing run/level pairs using the alternate scan.
        for p in pictures:
            data[p + 3] |= 0x04
    if update:
        # Change both tables after the first reference pair, before the
        # first slice of the next P picture. Later pictures inherit them.
        pos = data.index(b'\x00\x00\x01\x01', pictures[4])
        data[pos:pos] = matrix_update()
    (directory / f'{name}.m2v').write_bytes(data)


def main(directory):
    intra = ['-intra_matrix', ','.join(str(8 + 3 * (i // 8) + i % 8) for i in range(64))]
    inter = ['-inter_matrix', ','.join(str(12 + i // 8 + 2 * (i % 8)) for i in range(64))]
    nonlinear = ['-non_linear_quant', '1', '-qmax', '28']
    encode(directory, 'intra-matrix', *intra)
    encode(directory, 'inter-matrix', *inter)
    encode(directory, 'matrix-update', update=True)
    encode(directory, 'alternate-scan', alternate=True)
    encode(directory, 'intra-vlc', '-intra_vlc', '1')
    encode(directory, 'nonlinear', *nonlinear)
    for dc in (9, 10):
        encode(directory, f'dc{dc}', '-dc', str(dc))
    encode(directory, 'combined', *intra, *inter, *nonlinear, '-dc', '10',
           '-intra_vlc', '1', alternate=True)


if __name__ == '__main__':
    main(Path(sys.argv[1]))
