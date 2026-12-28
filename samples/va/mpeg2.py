"""Generate short MPEG-2 Main Profile streams."""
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


def encode(directory, name, *options, alternate=False, update=False, order=None):
    source = 'testsrc2=size=640x360:rate=30'
    if order:
        # Take the two fields from successive instants, not one static frame.
        source = f'testsrc2=size=640x360:rate=60,tinterlace=mode=interleave_{order}'
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-f', 'lavfi',
           '-i', source, '-frames:v', '12', '-an',
           '-c:v', 'mpeg2video', '-threads', '1', '-pix_fmt', 'yuv420p',
           '-g', '12', '-bf', '2', '-q:v', '4', *options, '-f', 'mpeg2video', '-']
    data = bytearray(subprocess.check_output(cmd))
    # Offsets point at the extension id after the start code.
    pictures = [m.end() for m in re.finditer(rb'\x00\x00\x01\xb5(?=[\x80-\x8f])', data)]
    if len(pictures) != 12:
        raise ValueError(f'{name}: expected 12 pictures')
    for p in pictures:
        structure = data[p + 2] & 3
        progressive = bool(data[p + 4] & 0x80)
        top_first = bool(data[p + 3] & 0x80)
        if structure != 3 or progressive != (order is None) or top_first != (order == 'top'):
            raise ValueError(f'{name}: unexpected picture structure or field order')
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


def unit(code, bits):
    size = (len(bits) + 7) // 8
    return b'\0\0\1' + bytes([code]) + int(bits.ljust(size * 8, '0'), 2).to_bytes(size, 'big')


def field_streams(directory):
    # FFmpeg encodes interlaced frames but cannot encode field pictures.
    # Intra field slices use the same syntax as progressive half-height I pictures.
    data = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
        'testsrc2=size=640x180:rate=30', '-frames:v', '8', '-c:v', 'mpeg2video',
        '-threads', '1', '-g', '1', '-q:v', '4', '-f', 'mpeg2video', '-'])
    pictures = data.split(b'\0\0\1\xb3')[1:]
    slices = [p[p.index(b'\0\0\1\x01'):] for p in pictures]
    if len(slices) != 8:
        raise ValueError('expected eight independent intra pictures')
    prefix = bytearray(data[:data.index(b'\0\0\1\xb8')])
    prefix[prefix.index(b'\0\0\1\xb5') + 5] &= ~8  # progressive_sequence
    for first, order in enumerate(('tff', 'bff')):
        for opening in ('II', 'IP'):
            groups = []
            for group in range(4):
                # Closed GOP with a 30 Hz time code for each three-frame group.
                body = bytearray(unit(0xb8, '0' * 12 + '1' + '0' * 6 + f'{group * 3:06b}10'))
                # One reference pair, another reference pair, then a B pair.
                for time, types in [(0, opening), (2, 'PP'), (1, 'BB')]:
                    for second, kind in enumerate(types):
                        parity = first ^ second
                        if kind == 'I':
                            payload = slices[group * 2 + second]
                        else:
                            payload = predicted_field(kind, parity, time == 0)
                        coding_type = 'IPB'.index(kind) + 1
                        motion = '0111' * (coding_type - 1)
                        body += unit(0, f'{time:010b}{coding_type:03b}' + '1' * 16 + motion + '0')
                        fcode = {'I': 0xffff, 'P': 0x11ff, 'B': 0x1111}[kind]
                        body += unit(0xb5, f'1000{fcode:016b}00{parity+1:02b}' + '0' * 10)
                        body += payload
                groups.append(body)
            # VDPAU truncates 360-line field pairs at line 352. Decode the
            # same 12 macroblock rows per field at full height for comparison.
            name = f'field-{opening.lower()}-{order}.m2v'
            for height, suffix in [(360, ''), (384, '.ref')]:
                prefix[5:7] = height.to_bytes(2, 'big')  # 640 has zero low width nibble
                (directory / (name + suffix)).write_bytes(b''.join(prefix + g for g in groups))


def predicted_field(kind, parity, local):
    # Field prediction, zero motion. Alternate between the two reference
    # fields by row. An opening I/P pair can only use its own first field.
    payload = bytearray()
    for row in range(12):
        select = 1 - parity if local else parity ^ (row & 1)
        mv = f'{select}11'
        # Macroblock type (forward or bidirectional), motion_type, vectors.
        mb = '00101' + mv if kind == 'P' else '1001' + mv + mv
        payload += unit(row + 1, '001000' + ('1' + mb) * 40)
    return payload


def main(directory):
    field_streams(directory)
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

    for order, label in [('top', 'tff'), ('bottom', 'bff')]:
        encode(directory, f'ildct-{label}', '-flags', '+ildct', order=order)
        encode(directory, f'ilme-{label}', '-flags', '+ildct+ilme', '-alternate_scan', '1',
               order=order)


if __name__ == '__main__':
    main(Path(sys.argv[1]))
