#!/usr/bin/env python3
"""
build_dtbo_noop.py - Build a 16 KB ABL-compatible no-op DTBO image for NX729J.

Nubia's SM8550 ABL (GKI v4) requires:
  1. A raw DTBO table matching all stock board/rev/custom0..3 entry IDs
     (no AVB footer rewrite that corrupts table offsets).
  2. Each overlay blob must carry a valid `compatible` string and a real
     `target = <&chosen>` (__fixups__) fragment rather than `target-path = "/"`.

Usage:
  python3 scripts/build_dtbo_noop.py <stock_dtbo.img> <out_dtbo_noop.img>
"""
import os
import struct
import subprocess
import sys
import tempfile

DTBO_MAGIC = 0xD7B7AB1E


def build_noop_overlay(dtc: str, compat: str) -> bytes:
    dts = f'''/dts-v1/;
/plugin/;

/ {{
    compatible = "{compat}";

    fragment@0 {{
        target = <&chosen>;
        __overlay__ {{
            nx729j,dtbo-noop = <1>;
        }};
    }};
}};
'''
    with tempfile.TemporaryDirectory() as td:
        dts_p = os.path.join(td, "noop.dts")
        dtb_p = os.path.join(td, "noop.dtbo")
        with open(dts_p, "w") as f:
            f.write(dts)
        subprocess.check_call([dtc, "-@", "-I", "dts", "-O", "dtb", "-o", dtb_p, dts_p])
        return open(dtb_p, "rb").read()


def main():
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <stock_dtbo.img> <out_dtbo_noop.img> [dtc]", file=sys.stderr)
        sys.exit(1)

    stock_path, out_path = sys.argv[1], sys.argv[2]
    dtc = sys.argv[3] if len(sys.argv) > 3 else "dtc"

    raw = open(stock_path, "rb").read()
    magic, total_size, hdr_size, entry_size, entry_count, entries_off, page_size, version = \
        struct.unpack_from(">8I", raw, 0)
    if magic != DTBO_MAGIC:
        raise SystemExit(f"Invalid DTBO magic: {magic:#x}")

    entries = []
    for i in range(entry_count):
        off = entries_off + i * entry_size
        size, d_off, eid, rev, c0, c1, c2, c3 = struct.unpack_from(">8I", raw, off)
        entries.append((eid, rev, c0, c1, c2, c3))

    blob = build_noop_overlay(dtc, "qcom,kalama-mtp, qcom,kalama, qcom,mtp")
    blob_padded = blob.ljust((len(blob) + 7) & ~7, b"\x00")

    data_offset = (hdr_size + entry_count * entry_size + 7) & ~7
    new_total = (data_offset + len(blob_padded) + page_size - 1) & ~(page_size - 1)
    if new_total < 16384:
        new_total = 16384

    out = bytearray(new_total)
    struct.pack_into(">8I", out, 0,
                     DTBO_MAGIC, new_total, hdr_size, entry_size,
                     entry_count, hdr_size, page_size, version)
    for i, (eid, rev, c0, c1, c2, c3) in enumerate(entries):
        struct.pack_into(">8I", out, hdr_size + i * entry_size,
                         len(blob), data_offset, eid, rev, c0, c1, c2, c3)
    out[data_offset:data_offset + len(blob)] = blob

    with open(out_path, "wb") as f:
        f.write(out)
    print(f"Built {out_path}: {len(out)} bytes, {entry_count} entries, overlay={len(blob)} bytes")


if __name__ == "__main__":
    main()
