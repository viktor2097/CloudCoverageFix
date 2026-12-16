"""Make a compact precompiled difference from the original shader and validated replacement.
All processing here is offline. No compiler is needed on the player's machine.
"""
import argparse
from collections import defaultdict
import hashlib
from pathlib import Path
import struct

BLOCK = 128
MAGIC = b"CCF1"

def parts(buf):
    if buf[:4] != b"DXBC" or len(buf) != int.from_bytes(buf[24:28], 'little'):
        raise ValueError("Expected complete DXBC containers")
    n = int.from_bytes(buf[28:32], "little")
    if n > 32:
        raise ValueError("Bad part count")
    result = {}
    for i in struct.unpack_from(f"<{n}I",buf,32):
        key,size=struct.unpack_from("<4sI",buf,i)
        if key in result or i+8+size > len(buf):
            raise ValueError("Invalid container part")
        result[key]=buf[i+8:i+8+size]
    return result

def make(original, fixed):
    left,right=parts(original),parts(fixed)
    for k in (b"SFI0", b"ISG1", b"OSG1", b"PSV0"):
        if left[k] != right[k]:
            raise ValueError("Pipeline interface changed")
    source = left[b"DXIL"]
    if source[:4] != right[b"DXIL"][:4] or source == right[b"DXIL"]:
        raise ValueError("Shader model mismatch or no change")
    if not 1024 <= len(fixed) <= 65536 or not BLOCK <= len(source) <= 1024*1024:
        raise ValueError("Unsupported shader size")
    # DXIL uses variable-length bit codes. An inserted instruction can shift
    # every subsequent instruction by a non-integer number of bytes. Match
    # original bit ranges in small blocks to keep differences sparse.
    shifts = [(int.from_bytes(source,"little") >> s).to_bytes(len(source),"little") for s in range(8)]
    lookup=defaultdict(list)
    for s,data in enumerate(shifts):
        for i in range(len(data)-4):
            seed=data[i:i+4]
            if seed == b"\0\0\0\0":
                continue
            hits=lookup[seed]
            if len(hits)<12:
                hits.append(8*i+s)
    result=bytearray(struct.pack("<4sII32s32s", MAGIC,len(source),len(fixed),
        hashlib.sha256(source).digest(),hashlib.sha256(fixed).digest()))
    reference=0
    for start in range(0,len(fixed),BLOCK):
        dest=fixed[start:start+BLOCK]
        limit=(len(source)-len(dest))*8
        candidates={min(reference,limit), min(start*8,limit)}
        for j in range(0,len(dest)-3,4):
            for hit in lookup.get(dest[j:j+4],()):
                candidate=hit-8*j
                if 0 <= candidate <= limit:
                    candidates.add(candidate)
        def block(bit):
            return shifts[bit%8][bit//8:bit//8+len(dest)]
        bit=max(candidates,key=lambda i:(sum(a==b for a,b in zip(block(i),dest)), -abs(i-reference), -i))
        result.extend(struct.pack("<I",bit))
        # Store only the changed bits relative to the player's original program.
        result.extend(a^b for a,b in zip(block(bit),dest))
        reference=bit+8*BLOCK
    return bytes(result)

if __name__ == "__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("original",type=Path)
    cli.add_argument("corrected",type=Path)
    cli.add_argument("destination",type=Path)
    args=cli.parse_args()
    result=make(args.original.read_bytes(),args.corrected.read_bytes())
    args.destination.write_bytes(result)
    print(args.destination.name, len(result), "bytes", hashlib.sha256(result).hexdigest())
