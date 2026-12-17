r"""Only needed to regenerate patches. Run in an x64 Visual Studio Native Tools
prompt, with SDK 10.0.26100.0. Use your own DXBC files in a local directory.

    if not exist build mkdir build
    cl /nologo /std:c++17 /EHsc /O2 /LD /MT /Isrc /Fo:build\prepare.obj tools\prepare.cpp /link /OUT:build\prepare.dll
    python tools\rebuild.py local build\clouds.delta

By default the result must match src/clouds.delta exactly. To review a new
game build, pass --update and check the reported additions and omissions.
Keep original and assembled shader files local. DXC runs only at build time.
"""
import argparse
import ctypes
import os
import struct
from hashlib import md5, sha256
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = struct.Struct('<4sIII')
ITEM = struct.Struct('<IIII32s32sQ')
SDK = Path(os.environ.get('ProgramFiles(x86)', 'C:/Program Files (x86)')) / 'Windows Kits/10/bin/10.0.26100.0/x64/dxcompiler.dll'


def parts(blob):
    n, = struct.unpack_from('<I', blob, 28)
    chunks = {}
    for pos in struct.unpack_from(f'<{n}I', blob, 32):
        tag, length = struct.unpack_from('<4sI', blob, pos)
        chunks[tag] = blob[pos + 8:pos + 8 + length]
    return chunks


def strip_stats(blob):
    chunks = parts(blob)
    del chunks[b'STAT']
    n = len(chunks)
    data = bytearray(b'DXBC' + bytes(16) + blob[20:24] + struct.pack('<II', 0, n) + bytes(4*n))
    for j, (tag, body) in enumerate(chunks.items()):
        struct.pack_into('<I', data, 32 + j*4, len(data))
        data += struct.pack('<4sI', tag, len(body)) + body
    struct.pack_into('<I', data, 24, len(data))
    return bytes(data)


def convert(lib, operation, data):
    buf = ctypes.create_string_buffer(2**21)
    n = lib.convert(operation, data, len(data), buf, len(buf))
    if not n:
        raise ValueError(f'DXC operation {operation} failed')
    return buf[:n]


def build(lib, blob):
    original = parts(blob)
    program = original.get(b'DXIL')
    if not program or program[2:4] not in (b'\0\0',b'\5\0'):
        return None
    ir = convert(lib, 0, blob).rstrip(b'\0').decode().replace('\r','')
    if 'UniformBufferConstants_RenderVolumetricCloudParameters' not in ir:
        return None
    ir = ir[ir.index('target datalayout'):].encode()
    scratch = ctypes.create_string_buffer(2**21)
    kind = ctypes.c_uint32(255)
    n = lib.identify(ir, len(ir), blob, len(blob), scratch, len(scratch), ctypes.byref(kind))
    if not n:
        return None
    edited = scratch[:n]
    unsigned = strip_stats(convert(lib, 1, edited))
    signed = convert(lib, 2, unsigned)
    final = parts(signed)
    if signed[20:] != unsigned[20:] or final[b'HASH'] != bytes(4) + md5(final[b'DXIL'][24:]).digest():
        raise ValueError('Validation failed')
    if any(original[t] != final[t] for t in (b'SFI0', b'ISG1', b'OSG1', b'PSV0')):
        raise ValueError('Resource or stage interface changed')
    if program == final[b'DXIL'] or program[:4] != final[b'DXIL'][:4]:
        raise ValueError('Expected a change to the same DXIL stage')
    buf = ctypes.create_string_buffer(len(signed) * 3)
    n = lib.splice(program, len(program), signed, len(signed), buf, len(buf))
    if not n:
        raise ValueError('Could not generate delta')
    return kind.value, program, signed, buf[:n], edited.count(b'= select i1 %hasCoverage') // 2


def package(items):
    body, index = bytearray(), bytearray()
    for (size, digest), (kind, after, key, delta) in sorted(items.items()):
        index += ITEM.pack(size, len(body), len(delta), kind, digest, after, key)
        body += delta
    return HEADER.pack(b'CCF2', len(items), ITEM.size, 0) + index + body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    parser.add_argument('destination', type=Path)
    parser.add_argument('--dxc', type=Path, default=SDK)
    parser.add_argument('--update', action='store_true')
    args = parser.parse_args()
    if args.destination.resolve() == (ROOT / 'src/clouds.delta').resolve():
        parser.error('Write the new delta to a temporary file before reviewing it')
    lib = ctypes.CDLL(str(ROOT / 'build/prepare.dll'))
    if not lib.initialize(str(args.dxc.resolve())):
        raise OSError('Unable to load DXC')
    items = {}
    for path in sorted(args.folder.glob('*.dxbc')):
        blob = path.read_bytes()
        if len(blob) > 2**20 or len(blob) < 64 or blob[:4] != b'DXBC':
            continue
        result = build(lib, blob)
        if result is None:
            continue
        kind, program, signed, delta, _ = result
        key = int.from_bytes(blob[4:12], 'little')
        pair = len(program), sha256(program).digest()
        if pair not in items or key < items[pair][2]:
            items[pair] = kind, sha256(signed).digest(), key, delta
    if not items:
        raise ValueError('No matching shaders')
    data = package(items)
    reference = ROOT / 'src/clouds.delta'
    if reference.is_file():
        prior = reference.read_bytes()
        keys = {entry[-1] for entry in ITEM.iter_unpack(prior[HEADER.size:HEADER.size + HEADER.unpack_from(prior)[1] * ITEM.size])}
        new = {v[2] for v in items.values()}
        for name, changes in [('added', new - keys), ('omitted', keys - new)]:
            if changes:
                print(name, ' '.join(f'{x:016X}' for x in sorted(changes)))
        if data != prior and not args.update:
            raise ValueError('Rebuild differs from the checked-in patches')
    elif not args.update:
        raise ValueError('Missing reference delta')
    args.destination.write_bytes(data)
    print(f'{len(items)} programs, {len(data)} bytes, SHA-256 {sha256(data).hexdigest()}')


if __name__ == '__main__':
    main()
