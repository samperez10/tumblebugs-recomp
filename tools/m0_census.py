#!/usr/bin/env python3
"""Milestone 0 binary census for Tumblebugs (2005) game.dll.

Inspects PE32 headers, sections, exports, all 232 imports (resolving audiow32.dll
SEAL ordinals), MSVC 6.0 FuncInfo EH tables (0x19930520), and x86 instruction
mnemonic coverage.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import struct
import sys
from typing import Dict, List

import capstone
import pefile

EXPECTED_GAME_DLL_MD5 = "26f0da05c6dd7a0d249e81ff01f12684"

# SEAL audiow32.dll ordinal -> export name mapping (from audiow32.dll export table)
SEAL_ORDINAL_NAMES: Dict[int, str] = {
    100: "AInitialize",
    101: "AGetVersion",
    102: "AGetAudioNumDevs",
    103: "AGetAudioDevCaps",
    104: "AGetErrorText",
    105: "APingAudio",
    106: "AOpenAudio",
    107: "ACloseAudio",
    108: "AUpdateAudio",
    109: "AOpenVoices",
    110: "ACloseVoices",
    111: "ASetAudioCallback",
    112: "ASetAudioTimerProc",
    113: "ASetAudioTimerRate",
    114: "AGetAudioDataAvail",
    115: "ACreateAudioData",
    116: "ADestroyAudioData",
    117: "AWriteAudioData",
    118: "ACreateAudioVoice",
    119: "ADestroyAudioVoice",
    120: "APlayVoice",
    121: "APrimeVoice",
    122: "AStartVoice",
    123: "AStopVoice",
    124: "ASetVoicePosition",
    125: "ASetVoiceFrequency",
    126: "ASetVoiceVolume",
    127: "ASetVoicePanning",
    128: "AGetVoicePosition",
    129: "AGetVoiceFrequency",
    130: "AGetVoiceVolume",
    131: "AGetVoicePanning",
    132: "AGetVoiceStatus",
    133: "APlayModule",
    134: "AStopModule",
    135: "APauseModule",
    136: "AResumeModule",
    137: "ASetModuleVolume",
    138: "ASetModulePosition",
    139: "AGetModuleVolume",
    140: "AGetModulePosition",
    141: "AGetModuleStatus",
    142: "ALoadModuleFile",
    143: "AFreeModuleFile",
    144: "ALoadWaveFile",
    145: "AFreeWaveFile",
    146: "ASetModuleCallback",
    147: "AGetModuleTrack",
    148: "ASetAudioMixerValue",
    149: "AUpdateAudioEx",
    150: "ABeginUpdate",
    151: "AEndUpdate",
}


def run_census(dll_path: str, json_out: str | None = None) -> dict:
    raw = open(dll_path, "rb").read()
    md5 = hashlib.md5(raw).hexdigest()
    sha256 = hashlib.sha256(raw).hexdigest()
    pe = pefile.PE(data=raw, fast_load=False)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()

    sections = []
    text_sec = None
    for s in pe.sections:
        name = s.Name.rstrip(b"\x00").decode("latin1")
        if name == ".text":
            text_sec = s
        sections.append({
            "name": name,
            "va": base + s.VirtualAddress,
            "vsize": s.Misc_VirtualSize,
            "raw_size": s.SizeOfRawData,
            "chars": s.Characteristics,
        })

    exports = []
    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        for exp in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            exports.append({
                "ordinal": exp.ordinal,
                "name": exp.name.decode("latin1") if exp.name else f"ord#{exp.ordinal}",
                "va": base + exp.address,
            })

    imports: Dict[str, List[dict]] = {}
    total_imports = 0
    for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        dll = entry.dll.decode("latin1")
        syms = []
        for imp in entry.imports:
            if imp.name:
                name = imp.name.decode("latin1")
            else:
                if dll.lower() == "audiow32.dll" and imp.ordinal in SEAL_ORDINAL_NAMES:
                    name = f"ord#{imp.ordinal} ({SEAL_ORDINAL_NAMES[imp.ordinal]})"
                else:
                    name = f"ord#{imp.ordinal}"
            syms.append({"name": name, "ordinal": imp.ordinal, "iat_va": imp.address})
            total_imports += 1
        imports[dll] = syms

    # MSVC 6.0 FuncInfo (0x19930520) census
    magic = struct.pack("<I", 0x19930520)
    pos = 0
    eh_funcinfos = 0
    eh_with_try = 0
    eh_unwind_actions = set()
    eh_catch_handlers = set()
    text_lo = base + text_sec.VirtualAddress
    text_hi = text_lo + text_sec.Misc_VirtualSize

    while True:
        i = img.find(magic, pos)
        if i == -1:
            break
        pos = i + 4
        if i + 28 > len(img):
            break
        _m, max_state, p_unwind, n_try, p_try, _n_ip, _p_ip = struct.unpack_from("<7I", img, i)
        if max_state > 256 or n_try > 64:
            continue
        eh_funcinfos += 1
        if max_state > 0 and base <= p_unwind < base + len(img) - max_state * 8:
            for st in range(max_state):
                _prev, action = struct.unpack_from("<iI", img, p_unwind - base + st * 8)
                if text_lo <= action < text_hi:
                    eh_unwind_actions.add(action)
        if n_try > 0 and base <= p_try < base + len(img) - n_try * 20:
            eh_with_try += 1
            for t in range(n_try):
                _tl, _th, _ch, n_catches, p_handlers = struct.unpack_from("<5I", img, p_try - base + t * 20)
                if n_catches <= 16 and base <= p_handlers < base + len(img) - n_catches * 16:
                    for c in range(n_catches):
                        _adj, _ptype, _disp, addr = struct.unpack_from("<4I", img, p_handlers - base + c * 16)
                        if text_lo <= addr < text_hi:
                            eh_catch_handlers.add(addr)

    # Quick linear disassembly mnemonic census over .text
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    mnemonics = collections.Counter()
    tdata = text_sec.get_data()[: text_sec.Misc_VirtualSize]
    for ins in md.disasm(tdata, text_lo):
        mnemonics[ins.mnemonic] += 1

    report = {
        "file": os.path.basename(dll_path),
        "size": len(raw),
        "md5": md5,
        "md5_matches_canonical": (md5 == EXPECTED_GAME_DLL_MD5),
        "sha256": sha256,
        "image_base": hex(base),
        "entry_point": hex(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint),
        "size_of_image": hex(pe.OPTIONAL_HEADER.SizeOfImage),
        "linker": f"{pe.OPTIONAL_HEADER.MajorLinkerVersion}.{pe.OPTIONAL_HEADER.MinorLinkerVersion}",
        "sections": sections,
        "exports": exports,
        "import_dll_count": len(imports),
        "import_total": total_imports,
        "imports_by_dll": {k: len(v) for k, v in imports.items()},
        "msvc_eh": {
            "funcinfos": eh_funcinfos,
            "with_try_blocks": eh_with_try,
            "unique_unwind_actions": len(eh_unwind_actions),
            "unique_catch_handlers": len(eh_catch_handlers),
        },
        "linear_insn_count": sum(mnemonics.values()),
        "unique_mnemonics": len(mnemonics),
        "top_mnemonics": mnemonics.most_common(20),
    }

    print(f"=== Tumblebugs M0 Binary Census: {report['file']} ===")
    print(f"  Size: {report['size']:,} B | MD5: {md5} (canonical={report['md5_matches_canonical']})")
    print(f"  ImageBase: {report['image_base']} | EP: {report['entry_point']} | Linker: MSVC {report['linker']}")
    print(f"  Exports ({len(exports)}): " + ", ".join(f"{e['name']}@{hex(e['va'])}" for e in exports))
    print(f"  Imports: {total_imports} across {len(imports)} DLLs: {report['imports_by_dll']}")
    print(f"  MSVC EH (0x19930520): {eh_funcinfos} FuncInfos, {eh_with_try} try/catch funcs, "
          f"{len(eh_unwind_actions)} unwind funclets, {len(eh_catch_handlers)} catch handlers")
    print(f"  Linear scan: {report['linear_insn_count']:,} insns, {report['unique_mnemonics']} unique mnemonics")

    if json_out:
        os.makedirs(os.path.dirname(os.path.abspath(json_out)), exist_ok=True)
        with open(json_out, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)
        print(f"  Wrote census JSON -> {json_out}")
    return report


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dll", help="Path to game.dll")
    ap.add_argument("-o", "--json", help="Optional path to write JSON census report")
    args = ap.parse_args()
    run_census(args.dll, args.json)


if __name__ == "__main__":
    main()
