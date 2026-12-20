#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Unit test for wine/patches/1059-ntdll-ps5-emulate-hardware-breakpoints.patch.

Extracts the Dr7 decoding and 32-bit x86 loop-scanner helpers directly from
patch 1059, compiles them with the host C compiler, and verifies:
- Dr7 mode & length decoding (disabled, execute, write-only, read/write, 1/2/4/8 B),
- 32-bit x86 instruction length & disp32 extraction for direct [disp32] and SIB
  [reg*s+disp32] operands, plus rejection of control-flow opcodes inside XOL loops,
- Required patch invariants (guest RF tracking, WOW64 TEB32 debug-register mirror,
  subpage-step TF clearing, owning-thread NX promotion guard).
"""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "wine" / "patches" / "1059-ntdll-ps5-emulate-hardware-breakpoints.patch"


def extract_added_c_lines(patch_text: str, filename: str) -> str:
    in_file = False
    lines: list[str] = []
    for raw in patch_text.splitlines():
        if raw.startswith("+++ "):
            in_file = filename in raw
            continue
        if not in_file:
            continue
        if raw.startswith("@@ "):
            continue
        if raw.startswith("+") and not raw.startswith("+++"):
            lines.append(raw[1:])
        elif raw.startswith(" "):
            lines.append(raw[1:])
    return "\n".join(lines)


def extract_function(source: str, signature_prefix: str) -> str:
    start = source.index(signature_prefix)
    brace = source.index("{", start)
    depth = 0
    for idx in range(brace, len(source)):
        ch = source[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : idx + 1]
    raise AssertionError(f"Unbalanced braces for {signature_prefix}")


def main() -> int:
    assert PATCH.is_file(), f"Missing patch: {PATCH}"
    patch_text = PATCH.read_text(encoding="utf-8")

    # Verify key invariants are present in patch 1059
    for needle in [
        "hw_exec_rf",
        "get_wow_teb( NtCurrentTeb() )",
        "+ 0x1dc",
        "hw_exec_page_owned",
        "hw_watch_try_xol_loop",
        "hw_watch_range_overlaps",
        "virtual_watch_has_exec_page( (void *)RIP_sig(sigcontext) )",
        "virtual_watch_copy_target(",
        "virtual_watch_alias_span(",
        "virtual_watch_code_readable_len( code, 15 )",
        "decode_modrm_mem( sigcontext, code + pos, rex, is_64, addr, &reg )",
        "hw_insn_done_in_handler( data, fault_rip, RIP_sig(sigcontext) )",
        "data->hw_exec_step == fault_rip",
        "amd64_data->hw_exec_rf = ((context->EFlags & 0x10000) && hw_exec_match_mask( amd64_data, context->Rip )) ? 1 : 0;",
        "amd64_data->hw_exec_rf = ((context->EFlags & 0x10000) && hw_exec_match_mask( amd64_data, wow_frame->Eip )) ? 1 : 0;",
        "else munmap( alias, host_page_size );",
        "if (!(view->protect & SEC_IMAGE) && !is_view_valloc( view )) return;",
        "hit |= amd64_data->hw_watch_hit;",
        "virtual_subpage_step_done( data )",
        "watch_alias_pool_base",
    ]:
        assert needle in patch_text, f"Expected '{needle}' in {PATCH.name}"

    sig_src = extract_added_c_lines(patch_text, "signal_x86_64.c")
    fn_mode = extract_function(sig_src, "static inline unsigned int hw_bp_dr7_mode(")
    fn_len = extract_function(sig_src, "static inline ULONG64 hw_watch_len(")
    fn_modrm = extract_function(sig_src, "static int hw_x86_modrm_len_ext(")
    fn_insn = extract_function(sig_src, "static int hw_x86_simple_insn_len(")
    fn_overlap = extract_function(sig_src, "static BOOL hw_watch_range_overlaps(")
    fn_exec_match = extract_function(sig_src, "static BYTE hw_exec_match_mask(")
    fn_watch_range = extract_function(sig_src, "static BYTE hw_watch_match_mask_range(")
    fn_ea = extract_function(sig_src, "static int hw_x86_modrm_ea(")

    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    assert cc, "Host C compiler not found"

    harness = f"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>

typedef uint8_t BYTE;
typedef uint64_t ULONG64;
typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define EXCEPTION_READ_FAULT 0
#define EXCEPTION_WRITE_FAULT 1
#define EXCEPTION_EXECUTE_FAULT 8

struct amd64_thread_data
{{
    ULONG64 dr0, dr1, dr2, dr3, dr6, dr7;
}};

{fn_mode}

{fn_len}

{fn_modrm}

{fn_insn}

{fn_overlap}

{fn_exec_match}

{fn_watch_range}

{fn_ea}

int main(void)
{{
    /* 1. Dr7 mode & length decoding */
    assert(hw_bp_dr7_mode(0, 0) == 0);
    /* L0=1, R/W0=00 (execute) */
    assert(hw_bp_dr7_mode(0x1ULL, 0) == 2);
    assert(hw_bp_dr7_mode(0x1ULL, 1) == 0);
    /* L1=1, R/W1=00 (execute) */
    assert(hw_bp_dr7_mode(0x4ULL, 1) == 2);
    /* L0..L2=1, R/W=11 (read/write), LEN=11 (4 bytes): 0xffff0015 */
    assert(hw_bp_dr7_mode(0xffff0015ULL, 0) == 3);
    assert(hw_bp_dr7_mode(0xffff0015ULL, 1) == 3);
    assert(hw_bp_dr7_mode(0xffff0015ULL, 2) == 3);
    assert(hw_bp_dr7_mode(0xffff0015ULL, 3) == 0);
    assert(hw_watch_len(0xffff0015ULL, 0) == 4);
    /* Write-only (R/W=01), LEN=00 (1 byte), LEN=01 (2 bytes), LEN=10 (8 bytes) */
    assert(hw_bp_dr7_mode(0x00010001ULL, 0) == 1);
    assert(hw_watch_len(0x00010001ULL, 0) == 1);
    assert(hw_watch_len(0x00050001ULL, 0) == 2);
    assert(hw_watch_len(0x00090001ULL, 0) == 8);

    /* 2. 32-bit x86 instruction decoder & disp32 extraction on a CRC32 loop */
    const BYTE loop[] = {{
        0x0f, 0xb6, 0x1c, 0x0a,                   /* movzx ebx, byte [edx+ecx] (4) */
        0x8b, 0x06,                               /* mov eax, [esi]            (2) */
        0x33, 0xd8,                               /* xor ebx, eax              (2) */
        0x81, 0xe3, 0xff, 0x00, 0x00, 0x00,       /* and ebx, 0xff             (6) */
        0xc1, 0xe8, 0x08,                         /* shr eax, 8                (3) */
        0x33, 0x04, 0x9d, 0x48, 0x21, 0xd5, 0x01, /* xor eax, [ebx*4+0x1d52148](7) */
        0x83, 0xc2, 0x01,                         /* add edx, 1                (3) */
        0x3b, 0xd7,                               /* cmp edx, edi              (2) */
        0x89, 0x06                                /* mov [esi], eax            (2) */
    }};
    int disp_off = -1;
    size_t pos = 0;
    const int expected_lens[] = {{ 4, 2, 2, 6, 3, 7, 3, 2, 2 }};
    for (size_t i = 0; i < sizeof(expected_lens) / sizeof(expected_lens[0]); i++)
    {{
        int len = hw_x86_simple_insn_len(loop + pos, &disp_off);
        assert(len == expected_lens[i]);
        if (i == 5)
            assert(disp_off == 3); /* opcode(1) + modrm(1) + sib(1) -> disp32 at +3 */
        else
            assert(disp_off == -1);
        pos += (size_t)len;
    }}
    assert(pos == sizeof(loop));

    /* Direct moffs32: mov eax, [0x01d52c34] */
    const BYTE mov_moffs[] = {{ 0xa1, 0x34, 0x2c, 0xd5, 0x01 }};
    assert(hw_x86_simple_insn_len(mov_moffs, &disp_off) == 5);
    assert(disp_off == 1);

    /* Control-flow instructions must be rejected inside shadow XOL loops */
    const BYTE call_rel[] = {{ 0xe8, 0x00, 0x00, 0x00, 0x00 }};
    const BYTE jmp_rel[]  = {{ 0xeb, 0xfe }};
    const BYTE ret_op[]   = {{ 0xc3 }};
    assert(hw_x86_simple_insn_len(call_rel, &disp_off) == -1);
    assert(hw_x86_simple_insn_len(jmp_rel, &disp_off) == -1);
    assert(hw_x86_simple_insn_len(ret_op, &disp_off) == -1);

    /* 3. Per-thread watchpoint overlap check for cached shadow loops */
    struct amd64_thread_data t_disjoint = {{ .dr0 = 0x01d52640ULL, .dr7 = 0x000f0001ULL }};
    struct amd64_thread_data t_overlap  = {{ .dr0 = 0x01d52200ULL, .dr7 = 0x000f0001ULL }};
    struct amd64_thread_data t_disabled = {{ .dr0 = 0x01d52200ULL, .dr7 = 0ULL }};
    assert(!hw_watch_range_overlaps(&t_disjoint, 0x01d52148ULL, 1024));
    assert(hw_watch_range_overlaps(&t_overlap, 0x01d52148ULL, 1024));
    assert(!hw_watch_range_overlaps(&t_disabled, 0x01d52148ULL, 1024));

    /* 4. Exact-RIP execute-breakpoint matching (for EFLAGS.RF scoping) */
    struct amd64_thread_data t_exec = {{ .dr0 = 0x00c83410ULL, .dr7 = 0x1ULL }};
    assert(hw_exec_match_mask(&t_exec, 0x00c83410ULL) == 1);
    assert(hw_exec_match_mask(&t_exec, 0x00fdb723ULL) == 0);
    assert(hw_exec_match_mask(&t_exec, 0x00c83411ULL) == 0);

    /* 5. Multi-byte range overlap watchpoint matching */
    struct amd64_thread_data t_watch = {{ .dr0 = 0x0108dc18ULL, .dr1 = 0x0108dc20ULL, .dr7 = 0x001f0005ULL }};
    /* Dr0: 4-byte R/W at 0x0108dc18..0x0108dc1b; Dr1: 1-byte W-only at 0x0108dc20 */
    assert(hw_watch_match_mask_range(&t_watch, 0x0108dc16ULL, 4, EXCEPTION_READ_FAULT) == 1);
    assert(hw_watch_match_mask_range(&t_watch, 0x0108dc1cULL, 4, EXCEPTION_READ_FAULT) == 0);
    assert(hw_watch_match_mask_range(&t_watch, 0x0108dc1eULL, 4, EXCEPTION_READ_FAULT) == 0);
    assert(hw_watch_match_mask_range(&t_watch, 0x0108dc1eULL, 4, EXCEPTION_WRITE_FAULT) == 2);

    /* 6. Effective address of an emulated operand (a split access faults at the next page) */
    ULONG64 regs[16] = {{ 0 }}, ea = 0;
    regs[0] = 0x13ffeULL;              /* eax */
    regs[3] = 0x1000ULL;               /* ebx */
    regs[5] = 0x20000ULL;              /* ebp */
    regs[12] = 0x7f0000000000ULL;      /* r12 */
    const BYTE add_eax[] = {{ 0x00, 0x01 }};               /* add dword [eax], 1: modrm 00 */
    assert(hw_x86_modrm_ea(add_eax, 0, 0, regs, &ea) == 1 && ea == 0x13ffeULL);
    assert(ea != 0x14000ULL);  /* fault reported at the watched page start: not this operand */
    const BYTE disp8_ebp[] = {{ 0x45, 0xfc }};             /* [ebp-4] */
    assert(hw_x86_modrm_ea(disp8_ebp, 0, 0, regs, &ea) == 2 && ea == 0x1fffcULL);
    const BYTE sib_scaled[] = {{ 0x04, 0x98 }};            /* [eax+ebx*4] */
    assert(hw_x86_modrm_ea(sib_scaled, 0, 0, regs, &ea) == 2 && ea == 0x13ffeULL + 0x4000ULL);
    const BYTE sib_nobase[] = {{ 0x04, 0x9d, 0x48, 0x21, 0xd5, 0x01 }}; /* [ebx*4+0x1d52148] */
    assert(hw_x86_modrm_ea(sib_nobase, 0, 0, regs, &ea) == 6 && ea == 0x1d52148ULL + 0x4000ULL);
    const BYTE abs32[] = {{ 0x05, 0x34, 0x2c, 0xd5, 0x01 }}; /* [0x01d52c34] in 32-bit code */
    assert(hw_x86_modrm_ea(abs32, 0, 0, regs, &ea) == 5 && ea == 0x01d52c34ULL);
    assert(hw_x86_modrm_ea(abs32, 0, 1, regs, &ea) == -2);   /* RIP-relative in 64-bit code */
    const BYTE rex_b[] = {{ 0x04, 0x24 }};                 /* [rsp] with REX.B -> [r12] */
    assert(hw_x86_modrm_ea(rex_b, 0x41, 1, regs, &ea) == 2 && ea == 0x7f0000000000ULL);
    const BYTE wrap32[] = {{ 0x40, 0x80 }};                /* [eax-0x80] wraps in 32-bit code */
    regs[0] = 0x10ULL;
    assert(hw_x86_modrm_ea(wrap32, 0, 0, regs, &ea) == 2 && ea == 0xffffff90ULL);
    const BYTE reg_operand[] = {{ 0xc0 }};
    assert(hw_x86_modrm_ea(reg_operand, 0, 0, regs, &ea) == -1);

    printf("hw_breakpoints unit tests passed\\n");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        c_path = Path(tmp) / "test_hwbp.c"
        exe_path = Path(tmp) / "test_hwbp"
        c_path.write_text(harness, encoding="utf-8")
        subprocess.run([cc, "-Wall", "-Werror", "-O2", str(c_path), "-o", str(exe_path)], check=True)
        res = subprocess.run([str(exe_path)], capture_output=True, text=True, check=True)
        assert "hw_breakpoints unit tests passed" in res.stdout
    print("wine hw breakpoints passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
