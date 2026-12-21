#!/usr/bin/env python3
"""Static x86 -> C11 Lifter for Tumblebugs (2005) game.dll.

MSVC 6.0 PE32 DLL x86-to-C11 static recompiler with full MSVC C++ EH
(0x19930520 FuncInfo) support:
  - Seeds from PE OEP (DllMain), PE Exports (createClient, destroyClient),
    MSVC FuncInfo unwind/catch funclets, EH stubs, .rdata/.data vtables &
    code pointers, recursive CFG walk, and switch jump tables.
  - Emits pure-C11 RecompTryFrame (setjmp-backed) catch-continuation wrappers
    for all functions with TryBlockMap entries so _CxxThrowException unwinds
    and resumes natively.

Outputs in <out_dir>:
  - recomp_decls.h        : prototypes for all lifted functions & entry VAs
  - recomp_imports.h      : prototypes for all static PE imports
  - recomp_imports.c      : __attribute__((weak)) default stubs
  - recomp_dispatch.c     : recomp_dispatch(ctx, va) switch + external fallback
  - recomp_00.c .. _NN.c  : deterministic C11 translation units
  - recomp_manifest.json  : machine-readable manifest
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import re
import struct
import sys
from typing import Dict, List, Optional, Set, Tuple

import capstone
from capstone import x86 as cx86
import pefile

NUM_TUS = 24

REG32_MAP = {
    cx86.X86_REG_EAX: "eax",
    cx86.X86_REG_ECX: "ecx",
    cx86.X86_REG_EDX: "edx",
    cx86.X86_REG_EBX: "ebx",
    cx86.X86_REG_ESP: "esp",
    cx86.X86_REG_EBP: "ebp",
    cx86.X86_REG_ESI: "esi",
    cx86.X86_REG_EDI: "edi",
}
REG16_MAP = {
    cx86.X86_REG_AX: "eax",
    cx86.X86_REG_CX: "ecx",
    cx86.X86_REG_DX: "edx",
    cx86.X86_REG_BX: "ebx",
    cx86.X86_REG_SP: "esp",
    cx86.X86_REG_BP: "ebp",
    cx86.X86_REG_SI: "esi",
    cx86.X86_REG_DI: "edi",
}
REG8L_MAP = {
    cx86.X86_REG_AL: "eax",
    cx86.X86_REG_CL: "ecx",
    cx86.X86_REG_DL: "edx",
    cx86.X86_REG_BL: "ebx",
}
REG8H_MAP = {
    cx86.X86_REG_AH: "eax",
    cx86.X86_REG_CH: "ecx",
    cx86.X86_REG_DH: "edx",
    cx86.X86_REG_BH: "ebx",
}
ST_REG_MAP = {
    cx86.X86_REG_ST0: 0,
    cx86.X86_REG_ST1: 1,
    cx86.X86_REG_ST2: 2,
    cx86.X86_REG_ST3: 3,
    cx86.X86_REG_ST4: 4,
    cx86.X86_REG_ST5: 5,
    cx86.X86_REG_ST6: 6,
    cx86.X86_REG_ST7: 7,
}

CC_PRED = {
    "e": "cc_e", "z": "cc_e",
    "ne": "cc_ne", "nz": "cc_ne",
    "b": "cc_b", "c": "cc_b", "nae": "cc_b",
    "ae": "cc_ae", "nb": "cc_ae", "nc": "cc_ae",
    "be": "cc_be", "na": "cc_be",
    "a": "cc_a", "nbe": "cc_a",
    "s": "cc_s", "ns": "cc_ns",
    "p": "cc_p", "pe": "cc_p",
    "np": "cc_np", "po": "cc_np",
    "o": "cc_o", "no": "cc_no",
    "l": "cc_l", "nge": "cc_l",
    "ge": "cc_ge", "nl": "cc_ge",
    "le": "cc_le", "ng": "cc_le",
    "g": "cc_g", "nle": "cc_g",
}

JCC_PRED = {f"j{k}": v for k, v in CC_PRED.items()}
SETCC_PRED = {f"set{k}": v for k, v in CC_PRED.items()}
CMOVCC_PRED = {f"cmov{k}": v for k, v in CC_PRED.items()}

FCMOV_PRED = {
    "fcmovb": "cc_b",
    "fcmove": "cc_e",
    "fcmovbe": "cc_be",
    "fcmovu": "cc_p",
    "fcmovnb": "cc_ae",
    "fcmovne": "cc_ne",
    "fcmovnbe": "cc_a",
    "fcmovnu": "cc_np",
}

SIMD_GUARDED_PREFIXES = (
    "pf", "pi2", "pmul", "padd", "psub", "punpck", "pack", "pand", "por", "pxor",
    "psrl", "psll", "psra", "pcmp", "pavg", "pmax", "pmin", "psad", "pshuf",
    "pmadd", "pmov", "pswap", "pinsr", "pextr", "femms", "emms", "prefetch",
    "movq", "movd", "movaps", "movups", "movapd", "movupd", "movss", "movsd",
    "movhps", "movlps", "movhlps", "movlhps", "movmsk", "movnt",
    "addps", "subps", "mulps", "divps", "sqrtps", "rsqrtps", "rcpps", "maxps", "minps",
    "addss", "subss", "mulss", "divss", "sqrtss", "rsqrtss", "rcpss", "maxss", "minss",
    "addpd", "subpd", "mulpd", "divpd", "addsd", "subsd", "mulsd", "divsd",
    "andps", "andnps", "orps", "xorps", "andpd", "andnpd", "orpd", "xorpd",
    "cmpps", "cmpss", "cmppd", "cmpsd", "comiss", "ucomiss", "comisd", "ucomisd",
    "shufps", "shufpd", "unpckhps", "unpcklps", "unpckhpd", "unpcklpd",
    "cvt", "stmxcsr", "ldmxcsr", "sfence", "mfence", "lfence",
)


def is_simd_insn(insn: capstone.CsInsn) -> bool:
    m = insn.mnemonic
    op_str = insn.op_str
    if m in ("movsd", "cmpsd"):
        return "xmm" in op_str
    if m.startswith(SIMD_GUARDED_PREFIXES):
        return True
    return any(r in op_str for r in ("xmm", "mm0", "mm1", "mm2", "mm3", "mm4", "mm5", "mm6", "mm7"))


def sanitize_ident(dll: str, sym: str, used: Set[str], iat_va: int) -> str:
    dll_base = re.sub(r"\.dll$", "", dll, flags=re.IGNORECASE)
    dll_clean = re.sub(r"[^A-Za-z0-9_]", "_", dll_base)
    sym_clean = re.sub(r"[^A-Za-z0-9_]", "_", sym)
    sym_clean = re.sub(r"_+", "_", sym_clean).strip("_")
    cand = f"imp_{dll_clean}_{sym_clean}"
    if cand in used:
        cand = f"{cand}_{iat_va:08x}"
    used.add(cand)
    return cand


def parse_msvc_funcinfo(
    pe: pefile.PE, img: bytes, image_base: int, text_lo: int, text_hi: int
) -> Tuple[Set[int], Set[int], Set[int], Dict[int, List[int]]]:
    """Scan .rdata/.data for MSVC 6.0 (0x19930520) & 7.1 (0x19930522) FuncInfo tables.

    Returns (unwinds, catches, funcinfo_vas, funcinfo_try_handlers) where
    funcinfo_try_handlers maps funcinfo_va -> list of catch handler VAs for every
    FuncInfo that has nTryBlocks > 0.
    """
    unwinds: Set[int] = set()
    catches: Set[int] = set()
    funcinfo_vas: Set[int] = set()
    funcinfo_try_handlers: Dict[int, List[int]] = {}

    def va_to_off(va: int) -> Optional[int]:
        off = va - image_base
        if 0 <= off <= len(img) - 4:
            return off
        return None

    for sec in pe.sections:
        sname = sec.Name.rstrip(b"\x00")
        if sname not in (b".rdata", b".data"):
            continue
        sec_va = image_base + sec.VirtualAddress
        sdata = sec.get_data()[: sec.Misc_VirtualSize]
        for off in range(0, len(sdata) - 28, 4):
            magic = struct.unpack_from("<I", sdata, off)[0]
            if (magic & 0x1FFFFFFF) not in (0x19930520, 0x19930522):
                continue
            max_state, p_unwind, n_try, p_try = struct.unpack_from("<IIII", sdata, off + 4)
            if max_state > 512 or n_try > 128:
                continue
            valid = False
            if max_state > 0 and p_unwind != 0:
                uoff = va_to_off(p_unwind)
                if uoff is not None and uoff + max_state * 8 <= len(img):
                    ok = True
                    cand_u = []
                    for k in range(max_state):
                        to_st, action = struct.unpack_from("<iI", img, uoff + k * 8)
                        if to_st < -1 or to_st >= max_state:
                            ok = False
                            break
                        if action != 0:
                            if not (text_lo <= action < text_hi):
                                ok = False
                                break
                            cand_u.append(action)
                    if ok:
                        valid = True
                        unwinds.update(cand_u)
            fi_handlers: List[int] = []
            if n_try > 0 and p_try != 0:
                toff = va_to_off(p_try)
                if toff is not None and toff + n_try * 20 <= len(img):
                    for k in range(n_try):
                        _tl, _th, _ch, n_catches, p_handlers = struct.unpack_from(
                            "<iiiiI", img, toff + k * 20
                        )
                        if 0 <= n_catches <= 32 and p_handlers != 0:
                            hoff = va_to_off(p_handlers)
                            if hoff is not None and hoff + n_catches * 16 <= len(img):
                                for c in range(n_catches):
                                    _, _, _, addr_of_handler = struct.unpack_from(
                                        "<IIiI", img, hoff + c * 16
                                    )
                                    if text_lo <= addr_of_handler < text_hi:
                                        catches.add(addr_of_handler)
                                        fi_handlers.append(addr_of_handler)
                                        valid = True
            if valid:
                fi_va = sec_va + off
                funcinfo_vas.add(fi_va)
                if fi_handlers:
                    funcinfo_try_handlers[fi_va] = fi_handlers
    return unwinds, catches, funcinfo_vas, funcinfo_try_handlers


def discover_image(pe: pefile.PE) -> dict:
    """Discover reachable code, exports, EH tables, jump tables, and imports in a PE."""
    image_base = pe.OPTIONAL_HEADER.ImageBase
    oep_va = image_base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
    img = pe.get_memory_mapped_image()
    text_sec = next(s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text")
    text_lo = image_base + text_sec.VirtualAddress
    text_size = text_sec.Misc_VirtualSize
    text_hi = text_lo + text_size
    tdata = text_sec.get_data()[:text_size]

    rdata_secs = [s for s in pe.sections if s.Name.rstrip(b"\x00") == b".rdata"]
    if rdata_secs:
        rdata_sec = rdata_secs[0]
        rdata_lo = image_base + rdata_sec.VirtualAddress
        rdata_hi = rdata_lo + rdata_sec.Misc_VirtualSize
    else:
        rdata_lo, rdata_hi = 0, 0

    exports_map: Dict[str, int] = {}
    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        for exp in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            if exp.name:
                exports_map[exp.name.decode("latin1")] = image_base + exp.address

    iat_map: Dict[int, Tuple[str, str, str]] = {}
    used_names: Set[str] = set()
    if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        for imp in pe.DIRECTORY_ENTRY_IMPORT:
            dll = imp.dll.decode("latin1")
            for s in imp.imports:
                sym = s.name.decode("latin1") if s.name else f"ord_{s.ordinal}"
                cname = sanitize_ident(dll, sym, used_names, s.address)
                iat_map[s.address] = (dll, sym, cname)

    eh_unwinds, eh_catches, funcinfo_vas, funcinfo_try_handlers = parse_msvc_funcinfo(
        pe, img, image_base, text_lo, text_hi
    )

    func_entries: Set[int] = {oep_va}
    func_entries.update(exports_map.values())
    func_entries.update(eh_unwinds)
    func_entries.update(eh_catches)

    # .rdata / .data pointers into .text (vtables, function tables, callbacks)
    for sec in pe.sections:
        sname = sec.Name.rstrip(b"\x00")
        if sname in (b".rdata", b".data", b".data1"):
            sdata = sec.get_data()[: sec.Misc_VirtualSize]
            for off in range(0, len(sdata) - 3, 4):
                val = struct.unpack_from("<I", sdata, off)[0]
                if text_lo <= val < text_hi:
                    toff = val - text_lo
                    prev = tdata[toff - 1] if toff > 0 else 0xCC
                    b0 = tdata[toff]
                    is_likely_entry = (
                        prev in (0x00, 0xCC, 0x90, 0xC3, 0xC2)
                        or (val & 0xF) == 0
                        or tdata[toff : toff + 3] == b"\x55\x8b\xec"
                        or tdata[toff : toff + 2] == b"\xff\x25"
                        or b0 in (
                            0x55, 0x56, 0x57, 0x53, 0x51, 0x68, 0x6A, 0x83, 0x81, 0x8B, 0x8D,
                            0xA1, 0xB8, 0xB9, 0xBA, 0xBF, 0xC2, 0xC3, 0xC7, 0x33, 0x31,
                            0xD9, 0xDB, 0xDD, 0xE8, 0xE9, 0xFF,
                        )
                    )
                    if is_likely_entry:
                        func_entries.add(val)

    # EH stubs: mov eax, FuncInfo; jmp __CxxFrameHandler
    eh_stubs: Set[int] = set()
    eh_stub_to_funcinfo: Dict[int, int] = {}
    for i in range(len(tdata) - 10):
        if tdata[i] == 0xB8:
            fi_va = struct.unpack_from("<I", tdata, i + 1)[0]
            if fi_va in funcinfo_vas and tdata[i + 5] in (0xE9, 0xFF):
                stub_va = text_lo + i
                eh_stubs.add(stub_va)
                eh_stub_to_funcinfo[stub_va] = fi_va
    func_entries.update(eh_stubs)

    # IAT jump thunks (FF 25 [iat])
    for i in range(len(tdata) - 6):
        if tdata[i] == 0xFF and tdata[i + 1] == 0x25:
            tgt = struct.unpack_from("<I", tdata, i + 2)[0]
            if tgt in iat_map:
                func_entries.add(text_lo + i)

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True

    code_mask = bytearray(text_size)
    data_mask = bytearray(text_size)
    visited_starts: Set[int] = set()
    work: List[int] = sorted(func_entries)

    insns_by_addr: Dict[int, capstone.CsInsn] = {}
    jump_tables_by_jmp_va: Dict[int, Tuple[int, List[int], int]] = {}
    jump_tables: Dict[int, List[int]] = {}

    def add_seed(va: int, is_func: bool = False) -> None:
        if text_lo <= va < text_hi:
            if is_func:
                func_entries.add(va)
            if va not in visited_starts:
                work.append(va)

    def read_jump_table(tbl_va: int, max_entries: int = 256) -> List[int]:
        if tbl_va in jump_tables:
            return jump_tables[tbl_va]
        targets: List[int] = []
        off = tbl_va - text_lo
        for k in range(max_entries):
            if off + (k + 1) * 4 > text_size:
                break
            if any(code_mask[off + k * 4 : off + (k + 1) * 4]):
                break
            tgt = struct.unpack_from("<I", tdata, off + k * 4)[0]
            if text_lo <= tgt < text_hi:
                targets.append(tgt)
                for b in range(4):
                    data_mask[off + k * 4 + b] = 1
            else:
                break
        if targets:
            jump_tables[tbl_va] = targets
            for t in targets:
                add_seed(t, is_func=False)
        return targets

    # Pre-scan catch handlers for continuation VAs (mov eax, <va>; ret) so we seed them
    # as non-function block labels (NOT separate functions) during CFG walk.
    catch_continuations: Dict[int, Set[int]] = collections.defaultdict(set)

    while work:
        pc = work.pop()
        if not (text_lo <= pc < text_hi) or pc in visited_starts:
            continue
        rel = pc - text_lo
        if code_mask[rel] or data_mask[rel]:
            continue
        visited_starts.add(pc)

        recent: List[capstone.CsInsn] = []
        cur = pc
        while text_lo <= cur < text_hi:
            roff = cur - text_lo
            if code_mask[roff] or data_mask[roff]:
                break
            dec = list(md.disasm(tdata[roff : min(roff + 64, text_size)], cur, count=1))
            if not dec:
                break
            insn = dec[0]
            if roff + insn.size > text_size:
                break
            for k in range(insn.size):
                code_mask[roff + k] = 1
            insns_by_addr[insn.address] = insn
            recent.append(insn)
            if len(recent) > 8:
                recent.pop(0)

            m = insn.mnemonic
            for op in insn.operands:
                if op.type == cx86.X86_OP_IMM:
                    imm = op.imm & 0xFFFFFFFF
                    if text_lo <= imm < text_hi:
                        if m == "call":
                            add_seed(imm, is_func=True)
                        elif m.startswith("j") or m in ("loop", "loope", "loopne"):
                            add_seed(imm, is_func=False)
                        else:
                            off_imm = imm - text_lo
                            prev = tdata[off_imm - 1] if imm > text_lo else 0xCC
                            b0 = tdata[off_imm]
                            is_prologue = (
                                tdata[off_imm : off_imm + 3] == b"\x55\x8b\xec"
                                or b0 in (0x55, 0x6A, 0x83, 0x81, 0xA1, 0x56, 0x53, 0x57, 0x8B, 0xC3, 0xC2, 0xD9, 0xDD, 0x33, 0x31, 0xB8, 0xE9)
                            )
                            prev_is_ret_n = (off_imm >= 3 and tdata[off_imm - 3] == 0xC2 and tdata[off_imm - 1] == 0x00)
                            if (
                                prev in (0xCC, 0x90, 0xC3)
                                or prev_is_ret_n
                                or imm in eh_stubs
                                or (m in ("push", "mov") and is_prologue)
                            ):
                                add_seed(imm, is_func=True)

            if m == "jmp" and insn.operands:
                op0 = insn.operands[0]
                if op0.type == cx86.X86_OP_MEM:
                    disp = op0.mem.disp & 0xFFFFFFFF
                    if op0.mem.base == 0 and op0.mem.index == 0 and disp in iat_map:
                        pass
                    elif op0.mem.scale == 4 and text_lo <= disp < text_hi:
                        tgts = read_jump_table(disp)
                        bias = 0
                        # Scan backwards for negative-indexed jump tables (e.g. MSVC CRT memcpy/memmove `neg ecx; jmp [ecx*4+tbl]`)
                        neg_tgts: List[int] = []
                        for k in range(1, 17):
                            cand_va = disp - k * 4
                            if not (text_lo <= cand_va < text_hi - 3):
                                break
                            val = struct.unpack_from("<I", tdata, cand_va - text_lo)[0]
                            if text_lo <= val < text_hi and abs(val - insn.address) < 0x800:
                                neg_tgts.append(val)
                                add_seed(val, is_func=False)
                            else:
                                break
                        if neg_tgts:
                            neg_tgts.reverse()
                            bias = -len(neg_tgts)
                            tgts = neg_tgts + tgts
                        elif not tgts and text_lo <= disp + 4 < text_hi:
                            tgts = read_jump_table(disp + 4)
                            bias = 1
                        if tgts:
                            jump_tables_by_jmp_va[insn.address] = (disp, tgts, bias)
                    elif op0.mem.scale == 4 and rdata_lo <= disp < rdata_hi:
                        roff_t = disp - image_base
                        tgts = []
                        for k in range(256):
                            if roff_t + (k + 1) * 4 > len(img):
                                break
                            tgt = struct.unpack_from("<I", img, roff_t + k * 4)[0]
                            if text_lo <= tgt < text_hi:
                                tgts.append(tgt)
                                add_seed(tgt, is_func=False)
                            else:
                                break
                        if tgts:
                            jump_tables_by_jmp_va[insn.address] = (disp, tgts, 0)
                elif op0.type == cx86.X86_OP_REG:
                    for prev_i in reversed(recent[:-1]):
                        if prev_i.mnemonic == "mov" and len(prev_i.operands) == 2:
                            pop1 = prev_i.operands[1]
                            if pop1.type == cx86.X86_OP_MEM and pop1.mem.scale == 4:
                                disp = pop1.mem.disp & 0xFFFFFFFF
                                if text_lo <= disp < text_hi:
                                    tgts = read_jump_table(disp)
                                    if tgts:
                                        for t in tgts:
                                            func_entries.add(t)
                                    break

            if m in ("ret", "retn", "retf", "jmp", "int3", "ud2", "iretd", "hlt"):
                break
            cur = insn.address + insn.size

    # Extract catch handler continuation targets (mov eax, <cont_va> right before ret)
    # and make sure they are NOT marked as independent func_entries unless called directly.
    direct_call_targets: Set[int] = set()
    for ins in insns_by_addr.values():
        if ins.mnemonic == "call" and ins.operands and ins.operands[0].type == cx86.X86_OP_IMM:
            direct_call_targets.add(ins.operands[0].imm & 0xFFFFFFFF)

    for fi_va, handlers in funcinfo_try_handlers.items():
        for hva in handlers:
            h_vas, _ = collect_function_blocks(
                hva, insns_by_addr, func_entries, jump_tables_by_jmp_va, iat_map
            )
            for idx, va in enumerate(h_vas):
                ins = insns_by_addr[va]
                if (
                    ins.mnemonic == "mov"
                    and len(ins.operands) == 2
                    and ins.operands[0].type == cx86.X86_OP_REG
                    and ins.operands[0].reg == cx86.X86_REG_EAX
                    and ins.operands[1].type == cx86.X86_OP_IMM
                ):
                    cva = ins.operands[1].imm & 0xFFFFFFFF
                    if text_lo <= cva < text_hi and cva in insns_by_addr:
                        # Check if followed closely by ret/retn
                        nxt_ins = insns_by_addr.get(va + ins.size)
                        if nxt_ins and nxt_ins.mnemonic in ("ret", "retn"):
                            catch_continuations[fi_va].add(cva)
                            # Keep continuation inside owning function rather than splitting it out
                            if cva not in direct_call_targets and cva not in exports_map.values() and cva != oep_va:
                                func_entries.discard(cva)

    func_entries = {va for va in func_entries if va in insns_by_addr}

    return {
        "image_base": image_base,
        "oep": oep_va,
        "exports": exports_map,
        "text_lo": text_lo,
        "text_hi": text_hi,
        "img": img,
        "iat_map": iat_map,
        "insns": insns_by_addr,
        "func_entries": func_entries,
        "jump_tables_by_jmp_va": jump_tables_by_jmp_va,
        "eh_stub_to_funcinfo": eh_stub_to_funcinfo,
        "funcinfo_try_handlers": funcinfo_try_handlers,
        "catch_continuations": dict(catch_continuations),
    }


def collect_function_blocks(
    entry: int,
    insns: Dict[int, capstone.CsInsn],
    func_entries: Set[int],
    jump_tables_by_jmp_va: Dict[int, Tuple[int, List[int], int]],
    iat_map: Dict[int, Tuple[str, str, str]],
    extra_block_seeds: Optional[Set[int]] = None,
) -> Tuple[List[int], Set[int]]:
    owned: Set[int] = set()
    labels: Set[int] = set()
    work: List[int] = [entry]
    if extra_block_seeds:
        for s in sorted(extra_block_seeds):
            if s in insns and (s == entry or s not in func_entries):
                labels.add(s)
                work.append(s)
    visited_heads: Set[int] = set()

    while work:
        pc = work.pop()
        if pc in visited_heads or pc not in insns:
            continue
        if pc != entry and pc in func_entries:
            continue
        visited_heads.add(pc)

        cur = pc
        while cur in insns:
            if cur != entry and cur in func_entries:
                break
            if cur in owned:
                break
            insn = insns[cur]
            owned.add(cur)
            m = insn.mnemonic
            nxt = insn.address + insn.size

            if m == "jmp":
                if insn.address in jump_tables_by_jmp_va:
                    _, tgts, _ = jump_tables_by_jmp_va[insn.address]
                    for t in tgts:
                        if t in insns and (t == entry or t not in func_entries):
                            labels.add(t)
                            work.append(t)
                elif insn.operands and insn.operands[0].type == cx86.X86_OP_IMM:
                    tgt = insn.operands[0].imm & 0xFFFFFFFF
                    if tgt in insns and (tgt == entry or tgt not in func_entries):
                        labels.add(tgt)
                        work.append(tgt)
                break
            elif m in JCC_PRED or m in ("jecxz", "loop", "loope", "loopne"):
                tgt = insn.operands[0].imm & 0xFFFFFFFF
                if tgt in insns and (tgt == entry or tgt not in func_entries):
                    labels.add(tgt)
                    work.append(tgt)
                cur = nxt
            elif m in ("ret", "retn", "retf", "int3", "ud2", "iretd", "hlt"):
                break
            else:
                cur = nxt

    return sorted(owned), labels


class Lifter:
    def __init__(self, disc: dict) -> None:
        self.insns: Dict[int, capstone.CsInsn] = disc["insns"]
        self.func_entries: Set[int] = disc["func_entries"]
        self.iat_map: Dict[int, Tuple[str, str, str]] = disc["iat_map"]
        self.jump_tables: Dict[int, Tuple[int, List[int], int]] = disc["jump_tables_by_jmp_va"]
        self.text_lo: int = disc["text_lo"]
        self.text_hi: int = disc["text_hi"]
        self.eh_stub_to_funcinfo: Dict[int, int] = disc.get("eh_stub_to_funcinfo", {})
        self.funcinfo_try_handlers: Dict[int, List[int]] = disc.get("funcinfo_try_handlers", {})
        self.catch_continuations: Dict[int, Set[int]] = disc.get("catch_continuations", {})
        self.unhandled: collections.Counter = collections.Counter()
        self.simd_stubbed: collections.Counter = collections.Counter()
        self.overrides: Dict[int, List[str]] = {}
        self.try_wrapped_funcs: int = 0
        self._fn_setjmp_count: int = 0
        self._fn_has_eh_try: bool = False

        self.setjmp_iat_vas: Set[int] = {
            va for va, (_, sym, _) in self.iat_map.items() if sym in ("_setjmp3", "_setjmp", "setjmp")
        }
        self.setjmp_thunks: Set[int] = set()
        for fva in self.func_entries:
            ins = self.insns.get(fva)
            if (
                ins
                and ins.mnemonic == "jmp"
                and ins.operands
                and ins.operands[0].type == cx86.X86_OP_MEM
                and ins.operands[0].mem.base == 0
                and ins.operands[0].mem.index == 0
                and (ins.operands[0].mem.disp & 0xFFFFFFFF) in self.setjmp_iat_vas
            ):
                self.setjmp_thunks.add(fva)
            # Detect statically-linked MSVC _setjmp3 / longjmp (LIBCMT)
            img = disc.get("img")
            if img is not None and self.text_lo <= fva < self.text_hi - 48:
                off = fva - disc["image_base"]
                sig = bytes(img[off : off + 64])
                if sig.startswith(b"\x8b\x54\x24\x04\x89\x2a") and b"02CV" in sig:
                    self.setjmp_thunks.add(fva)
                elif sig.startswith(b"\x8b\x5c\x24\x04\x8b\x2b") and b"02CV" in sig:
                    self.overrides[fva] = ["recomp_longjmp(ctx);"]

    def _ret_stmt(self, pre: str = "") -> str:
        pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
        if pre:
            return f"{pre} {pop_eh}return;"
        return f"{pop_eh}return;"

    def mem_ea(self, op) -> str:
        parts: List[str] = []
        if op.mem.base != 0:
            bname = REG32_MAP.get(op.mem.base)
            if not bname:
                raise ValueError(f"unsupported base reg {op.mem.base}")
            parts.append(f"ctx->{bname}")
        if op.mem.index != 0:
            iname = REG32_MAP.get(op.mem.index)
            if not iname:
                raise ValueError(f"unsupported index reg {op.mem.index}")
            if op.mem.scale == 1:
                parts.append(f"ctx->{iname}")
            else:
                parts.append(f"(ctx->{iname} * {op.mem.scale}u)")
        disp = op.mem.disp & 0xFFFFFFFF
        if disp != 0 or not parts:
            parts.append(f"0x{disp:08x}u")
        return "(" + " + ".join(parts) + ")" if len(parts) > 1 else parts[0]

    def read_op(self, op, size_override: Optional[int] = None) -> str:
        sz = size_override or op.size
        if op.type == cx86.X86_OP_REG:
            r = op.reg
            if r in REG32_MAP:
                return f"ctx->{REG32_MAP[r]}"
            if r in REG16_MAP:
                return f"reg_get16(ctx->{REG16_MAP[r]})"
            if r in REG8L_MAP:
                return f"reg_get8l(ctx->{REG8L_MAP[r]})"
            if r in REG8H_MAP:
                return f"reg_get8h(ctx->{REG8H_MAP[r]})"
            raise ValueError(f"unsupported read reg {r}")
        if op.type == cx86.X86_OP_IMM:
            if sz == 1:
                return f"0x{op.imm & 0xFF:02x}u"
            if sz == 2:
                return f"0x{op.imm & 0xFFFF:04x}u"
            return f"0x{op.imm & 0xFFFFFFFF:08x}u"
        if op.type == cx86.X86_OP_MEM:
            ea = self.mem_ea(op)
            if op.mem.segment == cx86.X86_REG_FS:
                if sz != 4:
                    raise ValueError(f"unsupported fs read size {sz}")
                return f"fs_rd32(ctx, {ea})"
            if sz == 1:
                return f"mem_rd8(ctx->mem, {ea})"
            if sz == 2:
                return f"mem_rd16(ctx->mem, {ea})"
            if sz == 4:
                return f"mem_rd32(ctx->mem, {ea})"
            if sz == 8:
                return f"mem_rd64(ctx->mem, {ea})"
            raise ValueError(f"unsupported mem read size {sz}")
        raise ValueError(f"unsupported op type {op.type}")

    def write_op(self, op, val_expr: str, size_override: Optional[int] = None) -> str:
        sz = size_override or op.size
        if op.type == cx86.X86_OP_REG:
            r = op.reg
            if r in REG32_MAP:
                return f"ctx->{REG32_MAP[r]} = ({val_expr});"
            if r in REG16_MAP:
                return f"reg_set16(&ctx->{REG16_MAP[r]}, (uint16_t)({val_expr}));"
            if r in REG8L_MAP:
                return f"reg_set8l(&ctx->{REG8L_MAP[r]}, (uint8_t)({val_expr}));"
            if r in REG8H_MAP:
                return f"reg_set8h(&ctx->{REG8H_MAP[r]}, (uint8_t)({val_expr}));"
            raise ValueError(f"unsupported write reg {r}")
        if op.type == cx86.X86_OP_MEM:
            ea = self.mem_ea(op)
            if op.mem.segment == cx86.X86_REG_FS:
                return f"fs_wr32(ctx, {ea}, (uint32_t)({val_expr}));"
            if sz == 1:
                return f"mem_wr8(ctx->mem, {ea}, (uint8_t)({val_expr}));"
            if sz == 2:
                return f"mem_wr16(ctx->mem, {ea}, (uint16_t)({val_expr}));"
            if sz == 4:
                return f"mem_wr32(ctx->mem, {ea}, (uint32_t)({val_expr}));"
            if sz == 8:
                return f"mem_wr64(ctx->mem, {ea}, (uint64_t)({val_expr}));"
            raise ValueError(f"unsupported mem write size {sz}")
        raise ValueError(f"unsupported write op type {op.type}")

    def read_fpu_mem(self, op) -> str:
        ea = self.mem_ea(op)
        if op.size == 4:
            return f"(double)mem_rd_f32(ctx->mem, {ea})"
        if op.size == 8:
            return f"mem_rd_f64(ctx->mem, {ea})"
        if op.size == 10:
            return f"mem_rd_f80_to_f64(ctx->mem, {ea})"
        raise ValueError(f"unsupported fpu mem size {op.size}")

    def read_fpu_int(self, op) -> str:
        ea = self.mem_ea(op)
        if op.size == 2:
            return f"(double)(int16_t)mem_rd16(ctx->mem, {ea})"
        if op.size == 4:
            return f"(double)(int32_t)mem_rd32(ctx->mem, {ea})"
        if op.size == 8:
            return f"(double)(int64_t)mem_rd64(ctx->mem, {ea})"
        raise ValueError(f"unsupported fpu int size {op.size}")

    def branch_target(self, target_va: int, entry: int, owned_set: Set[int]) -> str:
        if target_va in owned_set and (target_va == entry or target_va not in self.func_entries):
            return f"goto L_{target_va:08x};"
        pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
        if target_va in self.func_entries:
            return f"{{ {pop_eh}sub_{target_va:08x}(ctx); return; }}"
        return f"{{ {pop_eh}recomp_dispatch(ctx, 0x{target_va:08x}u); return; }}"

    def bits_suffix(self, sz: int) -> str:
        if sz == 1:
            return "8"
        if sz == 2:
            return "16"
        if sz == 4:
            return "32"
        raise ValueError(f"unsupported integer op size {sz}")

    def lift_insn(self, insn: capstone.CsInsn, entry: int, owned_set: Set[int]) -> str:
        m = insn.mnemonic
        ops = insn.operands
        va = insn.address
        nxt = va + insn.size

        if m.startswith("lock "):
            m = m[5:]

        if m in ("nop", "wait", "fwait", "fnop"):
            return "/* nop */"
        if m in ("int3", "int1", "ud2", "hlt", "iretd"):
            return self._ret_stmt(f'recomp_unimplemented(ctx, 0x{va:08x}u, "{m}");')
        if m in ("out", "in", "outsb", "outsw", "outsd", "insb", "insw", "insd", "cli", "sti", "retf", "lcall", "ljmp"):
            return self._ret_stmt(f'recomp_unimplemented(ctx, 0x{va:08x}u, "privileged/far {m}");')
        if m == "cpuid":
            return "recomp_cpuid(ctx);"
        if m == "rdtsc":
            return "recomp_rdtsc(ctx);"
        if is_simd_insn(insn):
            self.simd_stubbed[m] += 1
            return f'recomp_unimplemented(ctx, 0x{va:08x}u, "CPUID-guarded SIMD {m} {insn.op_str}");'

        # Flags & misc scalar
        if m == "sahf":
            return "ctx->eflags = (ctx->eflags & ~0xD5u) | (((ctx->eax >> 8) & 0xD5u));"
        if m == "lahf":
            return "reg_set8h(&ctx->eax, (uint8_t)((ctx->eflags & 0xD5u) | 0x02u));"
        if m == "clc":
            return "ctx->eflags &= ~RECOMP_FLAG_CF;"
        if m == "stc":
            return "ctx->eflags |= RECOMP_FLAG_CF;"
        if m == "cmc":
            return "ctx->eflags ^= RECOMP_FLAG_CF;"
        if m == "salc":
            return "reg_set8l(&ctx->eax, (ctx->eflags & RECOMP_FLAG_CF) ? 0xFFu : 0x00u);"
        if m == "cbw":
            return "reg_set16(&ctx->eax, (uint16_t)(int16_t)(int8_t)reg_get8l(ctx->eax));"
        if m == "cwde":
            return "ctx->eax = (uint32_t)(int32_t)(int16_t)reg_get16(ctx->eax);"
        if m == "cwd":
            return "reg_set16(&ctx->edx, ((int16_t)reg_get16(ctx->eax) < 0) ? 0xFFFFu : 0u);"
        if m == "cdq":
            return "ctx->edx = ((int32_t)ctx->eax < 0) ? 0xFFFFFFFFu : 0u;"
        if m == "bswap":
            return self.write_op(ops[0], f"__builtin_bswap32({self.read_op(ops[0], 4)})", 4)
        if m in ("xlatb", "xlat"):
            return "reg_set8l(&ctx->eax, mem_rd8(ctx->mem, ctx->ebx + (uint32_t)reg_get8l(ctx->eax)));"

        # Data movement
        if m == "mov":
            seg_regs = (cx86.X86_REG_ES, cx86.X86_REG_CS, cx86.X86_REG_SS,
                        cx86.X86_REG_DS, cx86.X86_REG_FS, cx86.X86_REG_GS)
            if ops[0].type == cx86.X86_OP_REG and ops[0].reg in seg_regs:
                return "(void)ctx;"
            if ops[1].type == cx86.X86_OP_REG and ops[1].reg in seg_regs and ops[0].size == 2:
                return self.write_op(ops[0], "0x2bu", 2)
            return self.write_op(ops[0], self.read_op(ops[1], ops[0].size))
        if m == "movzx":
            return self.write_op(ops[0], f"(uint32_t)({self.read_op(ops[1])})")
        if m == "movsx":
            ssz = ops[1].size
            cast = "(int8_t)" if ssz == 1 else "(int16_t)"
            return self.write_op(ops[0], f"(uint32_t)(int32_t){cast}({self.read_op(ops[1])})")
        if m == "lea":
            return self.write_op(ops[0], self.mem_ea(ops[1]))
        if m in CMOVCC_PRED:
            sz = ops[0].size
            return f"if ({CMOVCC_PRED[m]}(ctx)) {{ {self.write_op(ops[0], self.read_op(ops[1], sz), sz)} }}"
        if m == "xchg":
            sz = ops[0].size
            ctype = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                b = self.bits_suffix(sz)
                return (
                    f"{{ uint32_t _ea = {ea}; {ctype} _t = mem_rd{b}(ctx->mem, _ea); "
                    f"mem_wr{b}(ctx->mem, _ea, {self.read_op(ops[1], sz)}); "
                    f"{self.write_op(ops[1], '_t', sz)} }}"
                )
            if ops[1].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[1])
                b = self.bits_suffix(sz)
                return (
                    f"{{ uint32_t _ea = {ea}; {ctype} _t = mem_rd{b}(ctx->mem, _ea); "
                    f"mem_wr{b}(ctx->mem, _ea, {self.read_op(ops[0], sz)}); "
                    f"{self.write_op(ops[0], '_t', sz)} }}"
                )
            return (
                f"{{ {ctype} _t = {self.read_op(ops[0], sz)}; "
                f"{self.write_op(ops[0], self.read_op(ops[1], sz), sz)} "
                f"{self.write_op(ops[1], '_t', sz)} }}"
            )
        if m == "xadd":
            sz = ops[0].size
            b = self.bits_suffix(sz)
            ctype = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return (
                    f"{{ uint32_t _ea = {ea}; {ctype} _old = mem_rd{b}(ctx->mem, _ea); "
                    f"{ctype} _sum = alu_add{b}(ctx, _old, {self.read_op(ops[1], sz)}); "
                    f"mem_wr{b}(ctx->mem, _ea, _sum); {self.write_op(ops[1], '_old', sz)} }}"
                )
            return (
                f"{{ {ctype} _old = {self.read_op(ops[0], sz)}; "
                f"{ctype} _sum = alu_add{b}(ctx, _old, {self.read_op(ops[1], sz)}); "
                f"{self.write_op(ops[0], '_sum', sz)} {self.write_op(ops[1], '_old', sz)} }}"
            )
        if m == "cmpxchg":
            sz = ops[0].size
            b = self.bits_suffix(sz)
            ctype = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
            acc_rd = {1: "reg_get8l(ctx->eax)", 2: "reg_get16(ctx->eax)", 4: "ctx->eax"}[sz]
            acc_wr = {
                1: "reg_set8l(&ctx->eax, _dst);",
                2: "reg_set16(&ctx->eax, _dst);",
                4: "ctx->eax = _dst;",
            }[sz]
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return (
                    f"{{ uint32_t _ea = {ea}; {ctype} _dst = mem_rd{b}(ctx->mem, _ea); "
                    f"(void)alu_sub{b}(ctx, {acc_rd}, _dst); "
                    f"if (cc_zf(ctx)) {{ mem_wr{b}(ctx->mem, _ea, {self.read_op(ops[1], sz)}); }} "
                    f"else {{ {acc_wr} }} }}"
                )
            return (
                f"{{ {ctype} _dst = {self.read_op(ops[0], sz)}; "
                f"(void)alu_sub{b}(ctx, {acc_rd}, _dst); "
                f"if (cc_zf(ctx)) {{ {self.write_op(ops[0], self.read_op(ops[1], sz), sz)} }} "
                f"else {{ {acc_wr} }} }}"
            )

        # Stack
        if m == "push":
            if ops[0].type == cx86.X86_OP_IMM:
                return f"push32(ctx, 0x{ops[0].imm & 0xFFFFFFFF:08x}u);"
            if ops[0].size == 2:
                return f"push16(ctx, {self.read_op(ops[0], 2)});"
            return f"push32(ctx, {self.read_op(ops[0], 4)});"
        if m == "pop":
            if ops[0].size == 2:
                return self.write_op(ops[0], "pop16(ctx)", 2)
            return self.write_op(ops[0], "pop32(ctx)", 4)
        if m in ("pushad", "pushal"):
            return (
                "{ uint32_t _sp = ctx->esp; push32(ctx, ctx->eax); push32(ctx, ctx->ecx); "
                "push32(ctx, ctx->edx); push32(ctx, ctx->ebx); push32(ctx, _sp); "
                "push32(ctx, ctx->ebp); push32(ctx, ctx->esi); push32(ctx, ctx->edi); }"
            )
        if m in ("popad", "popal"):
            return (
                "{ ctx->edi = pop32(ctx); ctx->esi = pop32(ctx); ctx->ebp = pop32(ctx); "
                "(void)pop32(ctx); ctx->ebx = pop32(ctx); ctx->edx = pop32(ctx); "
                "ctx->ecx = pop32(ctx); ctx->eax = pop32(ctx); }"
            )
        if m == "leave":
            return "ctx->esp = ctx->ebp; ctx->ebp = pop32(ctx);"
        if m == "pushfd":
            return "push32(ctx, ctx->eflags);"
        if m == "popfd":
            return "ctx->eflags = pop32(ctx);"

        # ALU binary ops
        if m in ("add", "adc", "sub", "sbb"):
            sz = ops[0].size
            b = self.bits_suffix(sz)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                rhs = self.read_op(ops[1], sz)
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, alu_{m}{b}(ctx, mem_rd{b}(ctx->mem, _ea), {rhs})); }}"
            return self.write_op(ops[0], f"alu_{m}{b}(ctx, {self.read_op(ops[0], sz)}, {self.read_op(ops[1], sz)})", sz)

        if m == "cmp":
            sz = ops[0].size
            b = self.bits_suffix(sz)
            return f"(void)alu_sub{b}(ctx, {self.read_op(ops[0], sz)}, {self.read_op(ops[1], sz)});"

        if m == "test":
            sz = ops[0].size
            b = self.bits_suffix(sz)
            return f"(void)alu_logic{b}(ctx, ({self.read_op(ops[0], sz)}) & ({self.read_op(ops[1], sz)}));"

        if m in ("and", "or", "xor"):
            op_c = {"and": "&", "or": "|", "xor": "^"}[m]
            sz = ops[0].size
            b = self.bits_suffix(sz)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                rhs = self.read_op(ops[1], sz)
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, alu_logic{b}(ctx, mem_rd{b}(ctx->mem, _ea) {op_c} ({rhs}))); }}"
            return self.write_op(ops[0], f"alu_logic{b}(ctx, ({self.read_op(ops[0], sz)}) {op_c} ({self.read_op(ops[1], sz)}))", sz)

        # Unary ALU
        if m in ("inc", "dec", "neg"):
            sz = ops[0].size
            b = self.bits_suffix(sz)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, alu_{m}{b}(ctx, mem_rd{b}(ctx->mem, _ea))); }}"
            return self.write_op(ops[0], f"alu_{m}{b}(ctx, {self.read_op(ops[0], sz)})", sz)

        if m == "not":
            sz = ops[0].size
            b = self.bits_suffix(sz)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, ~mem_rd{b}(ctx->mem, _ea)); }}"
            return self.write_op(ops[0], f"~({self.read_op(ops[0], sz)})", sz)

        # Shifts & rotates
        if m in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
            fn = "shl" if m == "sal" else m
            sz = ops[0].size
            b = self.bits_suffix(sz)
            cnt = self.read_op(ops[1], 1) if len(ops) == 2 else "1u"
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, alu_{fn}{b}(ctx, mem_rd{b}(ctx->mem, _ea), (uint8_t)({cnt}))); }}"
            return self.write_op(ops[0], f"alu_{fn}{b}(ctx, {self.read_op(ops[0], sz)}, (uint8_t)({cnt}))", sz)

        if m in ("shld", "shrd"):
            sz = ops[0].size
            b = self.bits_suffix(sz)
            src = self.read_op(ops[1], sz)
            cnt = self.read_op(ops[2], 1)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return f"{{ uint32_t _ea = {ea}; mem_wr{b}(ctx->mem, _ea, alu_{m}{b}(ctx, mem_rd{b}(ctx->mem, _ea), {src}, (uint8_t)({cnt}))); }}"
            return self.write_op(ops[0], f"alu_{m}{b}(ctx, {self.read_op(ops[0], sz)}, {src}, (uint8_t)({cnt}))", sz)

        # Bit test & scan
        if m in ("bt", "bts", "btr", "btc"):
            sz = ops[0].size
            b = self.bits_suffix(sz)
            bit = self.read_op(ops[1], sz)
            if ops[0].type == cx86.X86_OP_MEM:
                ea = self.mem_ea(ops[0])
                return f"alu_{m}_mem{b}(ctx, {ea}, (int32_t){bit});"
            if m == "bt":
                return f"(void)alu_bt{b}(ctx, {self.read_op(ops[0], sz)}, {bit});"
            return self.write_op(ops[0], f"alu_{m}{b}(ctx, {self.read_op(ops[0], sz)}, {bit})", sz)

        if m in ("bsf", "bsr"):
            sz = ops[0].size
            b = self.bits_suffix(sz)
            return f"{{ uint32_t _r = {self.read_op(ops[0], sz)}; if (alu_{m}{b}(ctx, {self.read_op(ops[1], sz)}, &_r)) {{ {self.write_op(ops[0], '_r', sz)} }} }}"

        # Multiply / Divide
        if m == "mul":
            b = self.bits_suffix(ops[0].size)
            return f"alu_mul{b}(ctx, {self.read_op(ops[0])});"
        if m == "imul":
            if len(ops) == 1:
                b = self.bits_suffix(ops[0].size)
                return f"alu_imul{b}_1(ctx, {self.read_op(ops[0])});"
            if len(ops) == 2:
                sz = ops[0].size
                b = self.bits_suffix(sz)
                return self.write_op(ops[0], f"alu_imul{b}(ctx, {self.read_op(ops[0], sz)}, {self.read_op(ops[1], sz)})", sz)
            if len(ops) == 3:
                sz = ops[0].size
                b = self.bits_suffix(sz)
                return self.write_op(ops[0], f"alu_imul{b}(ctx, {self.read_op(ops[1], sz)}, {self.read_op(ops[2], sz)})", sz)
        if m in ("div", "idiv"):
            b = self.bits_suffix(ops[0].size)
            return f"alu_{m}{b}(ctx, {self.read_op(ops[0])});"

        # Setcc
        if m in SETCC_PRED:
            return self.write_op(ops[0], f"({SETCC_PRED[m]}(ctx) ? 1u : 0u)", 1)

        # Control flow
        if m in JCC_PRED:
            tgt = ops[0].imm & 0xFFFFFFFF
            return f"if ({JCC_PRED[m]}(ctx)) {self.branch_target(tgt, entry, owned_set)}"
        if m == "jecxz":
            tgt = ops[0].imm & 0xFFFFFFFF
            return f"if (ctx->ecx == 0u) {self.branch_target(tgt, entry, owned_set)}"
        if m == "loop":
            tgt = ops[0].imm & 0xFFFFFFFF
            return f"if (--ctx->ecx != 0u) {self.branch_target(tgt, entry, owned_set)}"
        if m == "loope":
            tgt = ops[0].imm & 0xFFFFFFFF
            return f"if (--ctx->ecx != 0u && cc_zf(ctx)) {self.branch_target(tgt, entry, owned_set)}"
        if m == "loopne":
            tgt = ops[0].imm & 0xFFFFFFFF
            return f"if (--ctx->ecx != 0u && !cc_zf(ctx)) {self.branch_target(tgt, entry, owned_set)}"

        if m == "call":
            op0 = ops[0]
            if op0.type == cx86.X86_OP_IMM:
                tgt = op0.imm & 0xFFFFFFFF
                if tgt in self.setjmp_thunks:
                    jidx = self._fn_setjmp_count
                    self._fn_setjmp_count += 1
                    return (
                        f"{{ int _jr = setjmp(_recomp_jb[{jidx}]); "
                        f"if (_jr == 0) {{ recomp_setjmp_save(ctx, mem_rd32(ctx->mem, ctx->esp), &_recomp_jb[{jidx}], 0x{nxt:08x}u); ctx->eax = 0u; }} "
                        f"else {{ recomp_setjmp_restore(ctx, _jr); }} }}"
                    )
                if tgt in self.func_entries:
                    return f"push32(ctx, 0x{nxt:08x}u); sub_{tgt:08x}(ctx);"
                return f"push32(ctx, 0x{nxt:08x}u); recomp_dispatch(ctx, 0x{tgt:08x}u);"
            if (
                op0.type == cx86.X86_OP_MEM
                and op0.mem.base == 0
                and op0.mem.index == 0
                and (op0.mem.disp & 0xFFFFFFFF) in self.iat_map
            ):
                disp_va = op0.mem.disp & 0xFFFFFFFF
                if disp_va in self.setjmp_iat_vas:
                    jidx = self._fn_setjmp_count
                    self._fn_setjmp_count += 1
                    return (
                        f"{{ int _jr = setjmp(_recomp_jb[{jidx}]); "
                        f"if (_jr == 0) {{ recomp_setjmp_save(ctx, mem_rd32(ctx->mem, ctx->esp), &_recomp_jb[{jidx}], 0x{nxt:08x}u); ctx->eax = 0u; }} "
                        f"else {{ recomp_setjmp_restore(ctx, _jr); }} }}"
                    )
                _, _, cname = self.iat_map[disp_va]
                return f"push32(ctx, 0x{nxt:08x}u); {cname}(ctx);"
            return f"{{ uint32_t _t = {self.read_op(op0, 4)}; push32(ctx, 0x{nxt:08x}u); recomp_dispatch(ctx, _t); }}"

        if m == "jmp":
            op0 = ops[0]
            if op0.type == cx86.X86_OP_IMM:
                tgt = op0.imm & 0xFFFFFFFF
                return self.branch_target(tgt, entry, owned_set)
            if (
                op0.type == cx86.X86_OP_MEM
                and op0.mem.base == 0
                and op0.mem.index == 0
                and (op0.mem.disp & 0xFFFFFFFF) in self.iat_map
            ):
                _, _, cname = self.iat_map[op0.mem.disp & 0xFFFFFFFF]
                pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
                return f"{pop_eh}{cname}(ctx); return;"
            if va in self.jump_tables and op0.type == cx86.X86_OP_MEM and op0.mem.index != 0:
                _, tgts, bias = self.jump_tables[va]
                idx_reg = REG32_MAP[op0.mem.index]
                cases = []
                for idx, tgt in enumerate(tgts):
                    cval = (idx + bias) & 0xFFFFFFFF
                    cases.append(f"case 0x{cval:x}u: {self.branch_target(tgt, entry, owned_set)}")
                cases_str = " ".join(cases)
                ea = self.mem_ea(op0)
                pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
                return f"switch (ctx->{idx_reg}) {{ {cases_str} default: {pop_eh}recomp_dispatch(ctx, mem_rd32(ctx->mem, {ea})); return; }}"
            pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
            return f"{pop_eh}recomp_dispatch(ctx, {self.read_op(op0, 4)}); return;"

        if m in ("ret", "retn"):
            if ops:
                imm = ops[0].imm & 0xFFFF
                return self._ret_stmt(f"(void)pop32(ctx); ctx->esp += {imm}u;")
            return self._ret_stmt("(void)pop32(ctx);")

        # String operations
        if m == "cld":
            return "ctx->eflags &= ~RECOMP_FLAG_DF;"
        if m == "std":
            return "ctx->eflags |= RECOMP_FLAG_DF;"
        if m == "movsb":
            return "op_movsb(ctx);"
        if m == "movsw":
            return "op_movsw(ctx);"
        if m == "movsd":
            return "op_movsd_str(ctx);"
        if m == "rep movsb":
            return "op_rep_movsb(ctx);"
        if m == "rep movsw":
            return "op_rep_movsw(ctx);"
        if m == "rep movsd":
            return "op_rep_movsd(ctx);"
        if m == "stosb":
            return "op_stosb(ctx);"
        if m == "stosw":
            return "op_stosw(ctx);"
        if m == "stosd":
            return "op_stosd(ctx);"
        if m == "rep stosb":
            return "op_rep_stosb(ctx);"
        if m == "rep stosw":
            return "op_rep_stosw(ctx);"
        if m == "rep stosd":
            return "op_rep_stosd(ctx);"
        if m == "lodsb":
            return "op_lodsb(ctx);"
        if m == "lodsw":
            return "op_lodsw(ctx);"
        if m == "lodsd":
            return "op_lodsd(ctx);"
        if m == "scasb":
            return "op_scasb(ctx);"
        if m == "scasd":
            return "op_scasd(ctx);"
        if m == "cmpsb":
            return "op_cmpsb(ctx);"
        if m == "cmpsw":
            return "op_cmpsw(ctx);"
        if m == "cmpsd":
            return "op_cmpsd(ctx);"
        if m == "repne scasb":
            return "op_repne_scasb(ctx);"
        if m == "repne scasd":
            return "op_repne_scasd(ctx);"
        if m == "repe cmpsb":
            return "op_repe_cmpsb(ctx);"
        if m == "repe cmpsw":
            return "op_repe_cmpsw(ctx);"
        if m == "repe cmpsd":
            return "op_repe_cmpsd(ctx);"

        # x87 FPU constants & loads/stores
        if m == "fldz":
            return "fpu_push(ctx, 0.0);"
        if m == "fld1":
            return "fpu_push(ctx, 1.0);"
        if m == "fldpi":
            return "fpu_push(ctx, 3.14159265358979323846);"
        if m == "fldln2":
            return "fpu_push(ctx, 0.69314718055994530942);"
        if m == "fldlg2":
            return "fpu_push(ctx, 0.30102999566398119521);"
        if m == "fldl2e":
            return "fpu_push(ctx, 1.44269504088896340736);"
        if m == "fldl2t":
            return "fpu_push(ctx, 3.32192809488736234787);"
        if m == "fld":
            if ops[0].type == cx86.X86_OP_REG:
                idx = ST_REG_MAP[ops[0].reg]
                return f"{{ double _v = *fpu_st(ctx, {idx}); fpu_push(ctx, _v); }}"
            return f"fpu_push(ctx, {self.read_fpu_mem(ops[0])});"
        if m == "fild":
            return f"fpu_push(ctx, {self.read_fpu_int(ops[0])});"
        if m in ("fst", "fstp"):
            pop_s = " (void)fpu_pop(ctx);" if m == "fstp" else ""
            if ops[0].type == cx86.X86_OP_REG:
                idx = ST_REG_MAP[ops[0].reg]
                if idx == 0 and m == "fstp":
                    return "(void)fpu_pop(ctx);"
                return f"*fpu_st(ctx, {idx}) = *fpu_st(ctx, 0);{pop_s}"
            ea = self.mem_ea(ops[0])
            if ops[0].size == 4:
                return f"mem_wr_f32(ctx->mem, {ea}, (float)*fpu_st(ctx, 0));{pop_s}"
            if ops[0].size == 8:
                return f"mem_wr_f64(ctx->mem, {ea}, *fpu_st(ctx, 0));{pop_s}"
            if ops[0].size == 10:
                return f"mem_wr_f64_to_f80(ctx->mem, {ea}, *fpu_st(ctx, 0));{pop_s}"
            raise ValueError(f"unsupported {m} size {ops[0].size}")
        if m in ("fist", "fistp"):
            pop_s = " (void)fpu_pop(ctx);" if m == "fistp" else ""
            ea = self.mem_ea(ops[0])
            if ops[0].size == 2:
                return f"mem_wr16(ctx->mem, {ea}, (uint16_t)fpu_to_i16(ctx, *fpu_st(ctx, 0)));{pop_s}"
            if ops[0].size == 4:
                return f"mem_wr32(ctx->mem, {ea}, (uint32_t)fpu_to_i32(ctx, *fpu_st(ctx, 0)));{pop_s}"
            if ops[0].size == 8:
                return f"mem_wr64(ctx->mem, {ea}, (uint64_t)fpu_to_i64(ctx, *fpu_st(ctx, 0)));{pop_s}"
            raise ValueError(f"unsupported {m} size {ops[0].size}")
        if m == "fxch":
            if len(ops) >= 2:
                idx = ST_REG_MAP[ops[1].reg]
            elif len(ops) == 1:
                idx = ST_REG_MAP[ops[0].reg]
            else:
                idx = 1
            return f"{{ double _t = *fpu_st(ctx, 0); *fpu_st(ctx, 0) = *fpu_st(ctx, {idx}); *fpu_st(ctx, {idx}) = _t; }}"
        if m in FCMOV_PRED:
            idx = ST_REG_MAP[ops[1].reg] if len(ops) >= 2 else ST_REG_MAP[ops[0].reg]
            return f"if ({FCMOV_PRED[m]}(ctx)) *fpu_st(ctx, 0) = *fpu_st(ctx, {idx});"
        if m == "fchs":
            return "*fpu_st(ctx, 0) = -(*fpu_st(ctx, 0));"
        if m == "fabs":
            return "*fpu_st(ctx, 0) = fabs(*fpu_st(ctx, 0));"
        if m == "fsqrt":
            return "*fpu_st(ctx, 0) = sqrt(*fpu_st(ctx, 0));"
        if m == "fsin":
            return "*fpu_st(ctx, 0) = sin(*fpu_st(ctx, 0));"
        if m == "fcos":
            return "*fpu_st(ctx, 0) = cos(*fpu_st(ctx, 0));"
        if m == "fsincos":
            return "{ double _a = *fpu_st(ctx, 0); *fpu_st(ctx, 0) = sin(_a); fpu_push(ctx, cos(_a)); }"
        if m == "fptan":
            return "{ *fpu_st(ctx, 0) = tan(*fpu_st(ctx, 0)); fpu_push(ctx, 1.0); }"
        if m == "fpatan":
            return "{ double _x = fpu_pop(ctx); *fpu_st(ctx, 0) = atan2(*fpu_st(ctx, 0), _x); }"
        if m == "f2xm1":
            return "*fpu_st(ctx, 0) = exp2(*fpu_st(ctx, 0)) - 1.0;"
        if m == "fyl2x":
            return "{ double _x = fpu_pop(ctx); *fpu_st(ctx, 0) *= log2(_x); }"
        if m == "fyl2xp1":
            return "{ double _x = fpu_pop(ctx); *fpu_st(ctx, 0) *= log2(_x + 1.0); }"
        if m == "fscale":
            return "*fpu_st(ctx, 0) = ldexp(*fpu_st(ctx, 0), (int)trunc(*fpu_st(ctx, 1)));"
        if m == "fprem":
            return "fpu_prem(ctx, false);"
        if m == "fprem1":
            return "fpu_prem(ctx, true);"
        if m == "frndint":
            return "*fpu_st(ctx, 0) = fpu_round_cw(ctx, *fpu_st(ctx, 0));"
        if m == "ftst":
            return "fpu_cmp(ctx, *fpu_st(ctx, 0), 0.0);"
        if m == "fxam":
            return "fpu_fxam(ctx);"
        if m in ("fnstenv", "fstenv"):
            return f"fpu_fnstenv(ctx, {self.mem_ea(ops[0])});"
        if m == "fldenv":
            return f"fpu_fldenv(ctx, {self.mem_ea(ops[0])});"
        if m in ("fnstsw", "fstsw"):
            return self.write_op(ops[0], "fpu_fnstsw(ctx)", 2)
        if m in ("fnstcw", "fstcw"):
            return f"mem_wr16(ctx->mem, {self.mem_ea(ops[0])}, ctx->fpu_cw);"
        if m == "fldcw":
            return f"ctx->fpu_cw = mem_rd16(ctx->mem, {self.mem_ea(ops[0])});"
        if m in ("fnclex", "fclex"):
            return "ctx->fpu_sw &= 0x7F00u;"
        if m in ("fninit", "finit"):
            return "ctx->st_top = 0; ctx->fpu_cw = 0x037Fu; ctx->fpu_sw = 0;"
        if m in ("fnsave", "fsave"):
            return f"fpu_fsave(ctx, {self.mem_ea(ops[0])});"
        if m == "frstor":
            return f"fpu_frstor(ctx, {self.mem_ea(ops[0])});"
        if m == "ffree":
            return "/* ffree */"
        if m == "fdecstp":
            return "ctx->st_top = (ctx->st_top - 1) & 7;"
        if m == "fincstp":
            return "ctx->st_top = (ctx->st_top + 1) & 7;"

        # x87 arithmetic
        if m in ("fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp", "fmul", "fmulp", "fdiv", "fdivp", "fdivr", "fdivrp"):
            pop_s = " (void)fpu_pop(ctx);" if m.endswith("p") else ""
            base = m[:-1] if m.endswith("p") else m
            if len(ops) == 0:
                di, si = 1, 0
            elif len(ops) == 1:
                if ops[0].type == cx86.X86_OP_MEM:
                    rhs = self.read_fpu_mem(ops[0])
                    if base == "fadd":
                        return f"*fpu_st(ctx, 0) += {rhs};{pop_s}"
                    if base == "fsub":
                        return f"*fpu_st(ctx, 0) -= {rhs};{pop_s}"
                    if base == "fsubr":
                        return f"*fpu_st(ctx, 0) = ({rhs}) - *fpu_st(ctx, 0);{pop_s}"
                    if base == "fmul":
                        return f"*fpu_st(ctx, 0) *= {rhs};{pop_s}"
                    if base == "fdiv":
                        return f"*fpu_st(ctx, 0) /= {rhs};{pop_s}"
                    if base == "fdivr":
                        return f"*fpu_st(ctx, 0) = ({rhs}) / *fpu_st(ctx, 0);{pop_s}"
                else:
                    reg_idx = ST_REG_MAP[ops[0].reg]
                    if insn.bytes[0] == 0xD8:
                        di, si = 0, reg_idx
                    else:
                        di, si = reg_idx, 0
            else:
                di = ST_REG_MAP[ops[0].reg]
                si = ST_REG_MAP[ops[1].reg]
            if base == "fadd":
                return f"*fpu_st(ctx, {di}) += *fpu_st(ctx, {si});{pop_s}"
            if base == "fsub":
                return f"*fpu_st(ctx, {di}) -= *fpu_st(ctx, {si});{pop_s}"
            if base == "fsubr":
                return f"*fpu_st(ctx, {di}) = *fpu_st(ctx, {si}) - *fpu_st(ctx, {di});{pop_s}"
            if base == "fmul":
                return f"*fpu_st(ctx, {di}) *= *fpu_st(ctx, {si});{pop_s}"
            if base == "fdiv":
                return f"*fpu_st(ctx, {di}) /= *fpu_st(ctx, {si});{pop_s}"
            if base == "fdivr":
                return f"*fpu_st(ctx, {di}) = *fpu_st(ctx, {si}) / *fpu_st(ctx, {di});{pop_s}"

        if m in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
            rhs = self.read_fpu_int(ops[0])
            if m == "fiadd":
                return f"*fpu_st(ctx, 0) += {rhs};"
            if m == "fisub":
                return f"*fpu_st(ctx, 0) -= {rhs};"
            if m == "fisubr":
                return f"*fpu_st(ctx, 0) = ({rhs}) - *fpu_st(ctx, 0);"
            if m == "fimul":
                return f"*fpu_st(ctx, 0) *= {rhs};"
            if m == "fidiv":
                return f"*fpu_st(ctx, 0) /= {rhs};"
            if m == "fidivr":
                return f"*fpu_st(ctx, 0) = ({rhs}) / *fpu_st(ctx, 0);"

        if m in ("fcom", "fcomp", "fucom", "fucomp"):
            pop_s = " (void)fpu_pop(ctx);" if m.endswith("p") else ""
            if len(ops) == 0:
                rhs = "*fpu_st(ctx, 1)"
            elif ops[0].type == cx86.X86_OP_REG:
                rhs = f"*fpu_st(ctx, {ST_REG_MAP[ops[0].reg]})"
            else:
                rhs = self.read_fpu_mem(ops[0])
            return f"fpu_cmp(ctx, *fpu_st(ctx, 0), {rhs});{pop_s}"

        if m in ("fcompp", "fucompp"):
            return "fpu_cmp(ctx, *fpu_st(ctx, 0), *fpu_st(ctx, 1)); (void)fpu_pop(ctx); (void)fpu_pop(ctx);"

        if m in ("ficom", "ficomp"):
            pop_s = " (void)fpu_pop(ctx);" if m.endswith("p") else ""
            return f"fpu_cmp(ctx, *fpu_st(ctx, 0), {self.read_fpu_int(ops[0])});{pop_s}"

        if m in ("fcomi", "fcomip", "fcompi", "fucomi", "fucomip", "fucompi"):
            pop_s = " (void)fpu_pop(ctx);" if (m.endswith("p") or m.endswith("pi")) else ""
            idx = ST_REG_MAP[ops[1].reg] if len(ops) >= 2 else ST_REG_MAP[ops[0].reg]
            return f"fpu_cmpi(ctx, *fpu_st(ctx, 0), *fpu_st(ctx, {idx}));{pop_s}"

        self.unhandled[m] += 1
        return f'recomp_unimplemented(ctx, 0x{va:08x}u, "UNHANDLED {m} {insn.op_str}");'

    def _find_eh_try_info(self, vas: List[int]) -> Tuple[int, Set[int]]:
        """Detect if this function installs an MSVC EH handler stub with TryBlocks."""
        for va in vas[:16]:
            ins = self.insns[va]
            for op in ins.operands:
                if op.type == cx86.X86_OP_IMM:
                    imm = op.imm & 0xFFFFFFFF
                    fi_va = self.eh_stub_to_funcinfo.get(imm)
                    if fi_va and fi_va in self.funcinfo_try_handlers:
                        return fi_va, self.catch_continuations.get(fi_va, set())
        return 0, set()

    def lift_function(self, entry: int) -> Tuple[str, int]:
        override = self.overrides.get(entry)
        if override is not None:
            body = "\n".join(f"    {line}" for line in override)
            return f"void sub_{entry:08x}(CpuContext* ctx) {{\n{body}\n}}", 0

        vas, labels = collect_function_blocks(
            entry, self.insns, self.func_entries, self.jump_tables, self.iat_map
        )
        fi_va, cont_vas = self._find_eh_try_info(vas)
        if fi_va and cont_vas:
            vas, labels = collect_function_blocks(
                entry, self.insns, self.func_entries, self.jump_tables, self.iat_map,
                extra_block_seeds=cont_vas,
            )

        owned_set = set(vas)
        resume_targets = sorted(v for v in cont_vas if v in owned_set)
        self._fn_has_eh_try = bool(fi_va and resume_targets)
        if self._fn_has_eh_try:
            self.try_wrapped_funcs += 1
            for rva in resume_targets:
                labels.add(rva)

        self._fn_setjmp_count = 0
        lines: List[str] = [f"void sub_{entry:08x}(CpuContext* ctx) {{"]
        body_lines: List[str] = []

        if self._fn_has_eh_try:
            body_lines.append("    RecompTryFrame _eh_frame;")
            body_lines.append(
                f"    _eh_frame.funcinfo_va = 0x{fi_va:08x}u; _eh_frame.entry_esp = ctx->esp; _eh_frame.resume_va = 0u;"
            )
            body_lines.append("    recomp_try_push(ctx, &_eh_frame);")
            body_lines.append("    if (setjmp(_eh_frame.jb) != 0) {")
            body_lines.append("        switch (_eh_frame.resume_va) {")
            for rva in resume_targets:
                body_lines.append(f"            case 0x{rva:08x}u: goto L_{rva:08x};")
            body_lines.append('            default: recomp_unimplemented(ctx, _eh_frame.resume_va, "EH resume target missing"); recomp_try_pop(ctx, &_eh_frame); return;')
            body_lines.append("        }")
            body_lines.append("    }")

        if vas and vas[0] != entry:
            labels.add(entry)
            body_lines.append(f"    goto L_{entry:08x};")

        for idx, va in enumerate(vas):
            insn = self.insns[va]
            if va in labels:
                body_lines.append(f"L_{va:08x}:")
            try:
                stmt = self.lift_insn(insn, entry, owned_set)
            except ValueError as exc:
                self.unhandled[f"{insn.mnemonic}({exc})"] += 1
                stmt = f'recomp_unimplemented(ctx, 0x{va:08x}u, "UNHANDLED {insn.mnemonic} {insn.op_str}");'
            body_lines.append(f"    {stmt} /* 0x{va:08x}: {insn.mnemonic} {insn.op_str} */")

            m = insn.mnemonic
            if m not in ("ret", "retn", "retf", "jmp", "int3", "ud2", "iretd", "hlt"):
                nxt = va + insn.size
                next_emitted = vas[idx + 1] if (idx + 1 < len(vas)) else None
                if next_emitted != nxt:
                    pop_eh = "recomp_try_pop(ctx, &_eh_frame); " if self._fn_has_eh_try else ""
                    if nxt in owned_set:
                        body_lines.append(f"    goto L_{nxt:08x};")
                    elif nxt in self.func_entries:
                        body_lines.append(f"    {pop_eh}sub_{nxt:08x}(ctx); return;")
                    else:
                        body_lines.append(f"    {pop_eh}recomp_dispatch(ctx, 0x{nxt:08x}u); return;")

        if self._fn_setjmp_count > 0:
            lines.append(f"    jmp_buf _recomp_jb[{self._fn_setjmp_count}];")
        lines.extend(body_lines)
        lines.append("}")
        self._fn_has_eh_try = False
        return "\n".join(lines), len(vas)


def _write_if_changed(path: str, content: str) -> None:
    if os.path.exists(path):
        try:
            with open(path, "r", encoding="utf-8") as f:
                if f.read() == content:
                    return
        except OSError:
            pass
    with open(path, "w", encoding="utf-8") as f:
        f.write(content)


def lift_binary(pe_path: str, out_dir: str, num_tus: int = NUM_TUS, allow_unhandled: bool = False) -> dict:
    raw = open(pe_path, "rb").read()
    sha256 = hashlib.sha256(raw).hexdigest()
    pe = pefile.PE(data=raw)
    disc = discover_image(pe)
    lifter = Lifter(disc)

    sorted_entries = sorted(disc["func_entries"])
    os.makedirs(out_dir, exist_ok=True)

    # Emit recomp_decls.h
    decls_lines = [
        "#ifndef TUMBLEBUGS_RECOMP_DECLS_H",
        "#define TUMBLEBUGS_RECOMP_DECLS_H",
        '#include "recomp_runtime.h"',
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        f"#define RECOMP_IMAGE_BASE 0x{disc['image_base']:08x}u",
        f"#define RECOMP_OEP_VA 0x{disc['oep']:08x}u",
    ]
    for ename, eva in sorted(disc["exports"].items()):
        macro = re.sub(r"[^A-Za-z0-9_]", "_", ename).upper()
        decls_lines.append(f"#define RECOMP_EXP_{macro}_VA 0x{eva:08x}u")
    decls_lines.append(
        "static inline void recomp_call_oep(CpuContext* ctx) { recomp_dispatch(ctx, RECOMP_OEP_VA); }"
    )
    for va in sorted_entries:
        decls_lines.append(f"void sub_{va:08x}(CpuContext* ctx);")
    decls_lines += ["#ifdef __cplusplus", "}", "#endif", "#endif"]
    _write_if_changed(os.path.join(out_dir, "recomp_decls.h"), "\n".join(decls_lines) + "\n")

    # Emit recomp_imports.h & recomp_imports.c
    imp_h = [
        "#ifndef TUMBLEBUGS_RECOMP_IMPORTS_H",
        "#define TUMBLEBUGS_RECOMP_IMPORTS_H",
        '#include "recomp_runtime.h"',
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
    ]
    imp_c = ['#include "recomp_imports.h"', ""]
    manifest_imports = []
    for iat_va in sorted(disc["iat_map"]):
        dll, sym, cname = disc["iat_map"][iat_va]
        imp_h.append(f"void {cname}(CpuContext* ctx); /* 0x{iat_va:08x} {dll}!{sym} */")
        imp_c.append(f"__attribute__((weak)) void {cname}(CpuContext* ctx) {{")
        imp_c.append(f'    recomp_import_call(ctx, 0x{iat_va:08x}u, "{dll}", "{sym}");')
        imp_c.append("}")
        manifest_imports.append({"iat_va": hex(iat_va), "dll": dll, "sym": sym, "c_name": cname})
    imp_h += ["#ifdef __cplusplus", "}", "#endif", "#endif"]
    _write_if_changed(os.path.join(out_dir, "recomp_imports.h"), "\n".join(imp_h) + "\n")
    _write_if_changed(os.path.join(out_dir, "recomp_imports.c"), "\n".join(imp_c) + "\n")

    # Emit NUM_TUS deterministic translation units
    tu_chunks: List[List[int]] = [[] for _ in range(num_tus)]
    for i, va in enumerate(sorted_entries):
        tu_chunks[(i * num_tus) // max(1, len(sorted_entries))].append(va)

    total_emitted_insns = 0
    for tu_idx, chunk in enumerate(tu_chunks):
        tu_lines = [
            f"/* Generated by tools/lift.py — TU {tu_idx:02d}/{num_tus:02d} ({len(chunk)} functions) */",
            '#include "recomp_decls.h"',
            '#include "recomp_imports.h"',
            "",
        ]
        for va in chunk:
            code, cnt = lifter.lift_function(va)
            total_emitted_insns += cnt
            tu_lines.append(code)
            tu_lines.append("")
        _write_if_changed(os.path.join(out_dir, f"recomp_{tu_idx:02d}.c"), "\n".join(tu_lines))

    # Emit recomp_dispatch.c
    disp_lines = [
        '#include "recomp_decls.h"',
        '#include "recomp_imports.h"',
        "",
        "void recomp_dispatch(CpuContext* ctx, uint32_t va) {",
        "    switch (va) {",
    ]
    for va in sorted_entries:
        disp_lines.append(f"        case 0x{va:08x}u: sub_{va:08x}(ctx); return;")
    for iat_va in sorted(disc["iat_map"]):
        _, _, cname = disc["iat_map"][iat_va]
        disp_lines.append(f"        case 0x{iat_va:08x}u: {cname}(ctx); return;")
    disp_lines += [
        "        default: recomp_dispatch_external(ctx, va); return;",
        "    }",
        "}",
    ]
    _write_if_changed(os.path.join(out_dir, "recomp_dispatch.c"), "\n".join(disp_lines) + "\n")

    manifest = {
        "sha256": sha256,
        "image_base": hex(disc["image_base"]),
        "oep": hex(disc["oep"]),
        "exports": {k: hex(v) for k, v in disc["exports"].items()},
        "functions": len(sorted_entries),
        "eh_try_wrapped_functions": lifter.try_wrapped_funcs,
        "emitted_instructions": total_emitted_insns,
        "tus": num_tus,
        "simd_stubbed": dict(lifter.simd_stubbed),
        "unhandled_mnemonics": dict(lifter.unhandled),
        "imports": manifest_imports,
    }
    with open(os.path.join(out_dir, "recomp_manifest.json"), "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)

    if lifter.unhandled and not allow_unhandled:
        raise RuntimeError(f"Unhandled x86 mnemonics encountered: {dict(lifter.unhandled)}")
    return manifest


def main() -> int:
    ap = argparse.ArgumentParser(description="Tumblebugs x86 -> C11 Static Lifter")
    ap.add_argument("pe", help="Path to game.dll")
    ap.add_argument("-o", "--out", required=True, help="Output directory for generated C")
    ap.add_argument("--tus", type=int, default=NUM_TUS, help="Number of C translation units")
    ap.add_argument("--allow-unhandled", action="store_true", help="Do not fail on unhandled mnemonics")
    args = ap.parse_args()

    manifest = lift_binary(args.pe, args.out, num_tus=args.tus, allow_unhandled=args.allow_unhandled)
    print(
        f"LIFT OK: base={manifest['image_base']} oep={manifest['oep']} "
        f"funcs={manifest['functions']} eh_try_funcs={manifest['eh_try_wrapped_functions']} "
        f"insns={manifest['emitted_instructions']} tus={manifest['tus']} "
        f"simd_guarded={sum(manifest['simd_stubbed'].values())} "
        f"unhandled={len(manifest['unhandled_mnemonics'])} -> {args.out}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
