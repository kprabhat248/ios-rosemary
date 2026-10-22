#!/usr/bin/env python3
"""Convert a raw disk image to an Android sparse image (.simg).

Usage:
    python3 raw2simg.py INPUT.raw OUTPUT.simg
"""

import os
import sys
import time
import struct

BLK_SZ = 4096
CHUNK_TYPE_RAW = 0xCAC1
CHUNK_TYPE_FILL = 0xCAC2
CHUNK_TYPE_DONT_CARE = 0xCAC3

# Android sparse file header: 28 bytes
# chunk header: 12 bytes
FILE_HDR_SZ = 28
CHUNK_HDR_SZ = 12

MAX_CHUNK_BLKS = 32768  # 128 MB per chunk

def is_all_zero(buf):
    # Fast check: 64-bit int view or comparison
    return buf == b'\x00' * len(buf)

def convert_raw_to_simg(raw_path, simg_path, use_fill=True):
    total_size = os.path.getsize(raw_path)
    if total_size % BLK_SZ != 0:
        raise ValueError(f"Input file size {total_size} is not a multiple of block size {BLK_SZ}")

    total_blks = total_size // BLK_SZ
    print(f"[*] Converting {raw_path} ({total_size / (1024**3):.2f} GB, {total_blks} blocks) -> {simg_path}...")

    start_time = time.time()
    
    # We will write header placeholder, then chunks, then update header with total_chunks
    with open(raw_path, 'rb') as fin, open(simg_path, 'wb') as fout:
        # Reserve 28 bytes for header
        fout.write(b'\x00' * FILE_HDR_SZ)
        
        total_chunks = 0
        written_bytes = 0
        
        cur_type = None  # 'raw' or 'zero'
        cur_data = bytearray()
        cur_blks = 0

        def flush_chunk():
            nonlocal total_chunks, cur_type, cur_data, cur_blks
            if cur_blks == 0:
                return
            if cur_type == 'zero':
                if use_fill:
                    # CHUNK_TYPE_FILL: 12 bytes header + 4 bytes 0
                    hdr = struct.pack('<HHI I', CHUNK_TYPE_FILL, 0, cur_blks, 16)
                    fout.write(hdr + b'\x00\x00\x00\x00')
                else:
                    hdr = struct.pack('<HHI I', CHUNK_TYPE_DONT_CARE, 0, cur_blks, 12)
                    fout.write(hdr)
            else:
                hdr = struct.pack('<HHI I', CHUNK_TYPE_RAW, 0, cur_blks, CHUNK_HDR_SZ + len(cur_data))
                fout.write(hdr)
                fout.write(cur_data)
            total_chunks += 1
            cur_type = None
            cur_data = bytearray()
            cur_blks = 0

        # Read in large chunks (1 MB = 256 blocks)
        read_batch_blks = 256
        read_batch_bytes = read_batch_blks * BLK_SZ
        
        processed_blks = 0
        last_report = start_time

        while processed_blks < total_blks:
            buf = fin.read(read_batch_bytes)
            if not buf:
                break
            
            blks_in_buf = len(buf) // BLK_SZ
            for i in range(blks_in_buf):
                block = buf[i * BLK_SZ : (i + 1) * BLK_SZ]
                block_is_zero = is_all_zero(block)
                block_type = 'zero' if block_is_zero else 'raw'

                if cur_type is None:
                    cur_type = block_type
                elif cur_type != block_type or cur_blks >= MAX_CHUNK_BLKS:
                    flush_chunk()
                    cur_type = block_type

                cur_blks += 1
                if block_type == 'raw':
                    cur_data.extend(block)

            processed_blks += blks_in_buf
            now = time.time()
            if now - last_report > 3.0:
                pct = (processed_blks / total_blks) * 100
                speed = (processed_blks * BLK_SZ) / (1024 * 1024 * (now - start_time))
                print(f"[*] Progress: {pct:.1f}% ({processed_blks}/{total_blks} blks) - {speed:.1f} MB/s")
                last_report = now

        flush_chunk()

        # Write final header at beginning
        fout.seek(0)
        hdr = struct.pack('<IHHHHIIII',
            0xed26ff3a,      # magic
            1,               # major_version
            0,               # minor_version
            FILE_HDR_SZ,     # file_hdr_sz
            CHUNK_HDR_SZ,    # chunk_hdr_sz
            BLK_SZ,          # blk_sz
            total_blks,      # total_blks
            total_chunks,    # total_chunks
            0                # image_checksum
        )
        fout.write(hdr)

    elapsed = time.time() - start_time
    out_sz = os.path.getsize(simg_path)
    print(f"[+] Done in {elapsed:.1f}s. Sparse size: {out_sz / (1024**3):.2f} GB ({total_chunks} chunks).")

if __name__ == '__main__':
    if len(sys.argv) < 3:
        print("Usage: python3 raw2simg.py INPUT.raw OUTPUT.simg")
        sys.exit(1)
    convert_raw_to_simg(sys.argv[1], sys.argv[2])
