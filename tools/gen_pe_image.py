#!/usr/bin/env python3
"""Embed Tumblebugs game.dll's non-code PE sections (.rdata, .data, .rsrc, headers)
and IAT slots as C arrays so Android/host binaries map game.dll directly at
0x10000000 without needing a loose game.dll file on disk.
"""

from __future__ import annotations

import argparse
import os
import struct
import pefile


def generate_pe_image(dll_path: str, out_dir: str) -> None:
    raw = open(dll_path, "rb").read()
    pe = pefile.PE(data=raw)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    size_of_image = pe.OPTIONAL_HEADER.SizeOfImage
    ep_va = image_base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
    hdr_sz = pe.OPTIONAL_HEADER.SizeOfHeaders

    chunks = [("pe_headers", 0, raw[:hdr_sz])]
    for idx, sec in enumerate(pe.sections):
        sname = sec.Name.rstrip(b"\x00").decode("latin1")
        # Include .text as well because MSVC EH reads handler thunks (mov eax, FuncInfo)
        # and some runtime code inspects .text / .rdata / .data / .rsrc.
        sdata = sec.get_data()[: sec.SizeOfRawData]
        if sdata:
            clean = "".join(c if c.isalnum() else "_" for c in sname).strip("_") or f"sec{idx}"
            chunks.append((f"sec_{idx}_{clean}", sec.VirtualAddress, sdata))

    iat_slots = []
    if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        for entry in pe.DIRECTORY_ENTRY_IMPORT:
            for imp in entry.imports:
                iat_slots.append(imp.address)

    os.makedirs(out_dir, exist_ok=True)
    h_path = os.path.join(out_dir, "tb_pe_image.h")
    c_path = os.path.join(out_dir, "tb_pe_image.c")

    with open(h_path, "w", encoding="utf-8") as f:
        f.write(
            "#ifndef TUMBLEBUGS_PE_IMAGE_H\n"
            "#define TUMBLEBUGS_PE_IMAGE_H\n"
            "#include <stddef.h>\n"
            "#include <stdint.h>\n"
            "#ifdef __cplusplus\n"
            'extern "C" {\n'
            "#endif\n"
            "typedef struct TbPeChunk {\n"
            "    uint32_t rva;\n"
            "    const uint8_t* data;\n"
            "    size_t size;\n"
            "} TbPeChunk;\n"
            f"#define TB_PE_IMAGE_BASE 0x{image_base:08x}u\n"
            f"#define TB_PE_SIZE_OF_IMAGE 0x{size_of_image:08x}u\n"
            f"#define TB_PE_ENTRY_POINT 0x{ep_va:08x}u\n"
            "extern const TbPeChunk g_tb_pe_chunks[];\n"
            "extern const size_t g_tb_pe_chunk_count;\n"
            "extern const uint32_t g_tb_pe_iat_slots[];\n"
            "extern const size_t g_tb_pe_iat_count;\n"
            "#ifdef __cplusplus\n"
            "}\n"
            "#endif\n"
            "#endif\n"
        )

    with open(c_path, "w", encoding="utf-8") as f:
        f.write('#include "tb_pe_image.h"\n\n')
        for cname, _rva, data in chunks:
            f.write(f"static const uint8_t k_{cname}[{len(data)}] = {{\n")
            for i in range(0, len(data), 16):
                row = ",".join(f"0x{b:02x}" for b in data[i : i + 16])
                f.write(f"    {row},\n")
            f.write("};\n\n")
        f.write("const TbPeChunk g_tb_pe_chunks[] = {\n")
        for cname, rva, data in chunks:
            f.write(f"    {{ 0x{rva:08x}u, k_{cname}, {len(data)}u }},\n")
        f.write("};\n")
        f.write(f"const size_t g_tb_pe_chunk_count = {len(chunks)}u;\n\n")
        f.write("const uint32_t g_tb_pe_iat_slots[] = {\n")
        for i in range(0, len(iat_slots), 8):
            row = ", ".join(f"0x{va:08x}u" for va in iat_slots[i : i + 8])
            f.write(f"    {row},\n")
        f.write("};\n")
        f.write(f"const size_t g_tb_pe_iat_count = {len(iat_slots)}u;\n")

    print(
        f"PE IMAGE OK: base=0x{image_base:08x} size=0x{size_of_image:08x} "
        f"chunks={len(chunks)} iat={len(iat_slots)} -> {out_dir}"
    )


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dll", help="Path to game.dll")
    ap.add_argument("-o", "--out", required=True, help="Output directory")
    args = ap.parse_args()
    generate_pe_image(args.dll, args.out)


if __name__ == "__main__":
    main()
