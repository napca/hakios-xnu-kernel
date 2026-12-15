#!/usr/bin/env python3
"""Compile production entry-guard prefixes with real board readiness policy.

Only prefixes are compiled: all code after the guard is replaced by a trap.
This proves disabled admission has no downstream effects, not that the entire
imported driver compiles or that any authorized startup would be safe.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ImportedEntryGates(unittest.TestCase):
    def test_disabled_entry_guards(self):
        cases = [
            ("mi8_rproc.c", "mi8_wsmmu_map", "bool", "uint64_t physical, uint64_t size", "UINT64_MAX, UINT64_MAX", "false", "radio"),
            ("mi8_rproc.c", "mi8_wsmmu_unmap", "bool", "uint64_t physical, uint64_t size", "UINT64_MAX, UINT64_MAX", "false", "radio"),
            ("mi8_rproc.c", "wl_msa_assign", "int", "void *ctx, uint64_t phys, uint32_t size, bool secure, bool to_firmware", "NULL, UINT64_MAX, UINT32_MAX, false, true", "ENXIO", "radio"),
            ("mi8_rproc.c", "mi8_lx_fw_ready", "bool", "void", "", "false", "radio"),
            ("mi8_rproc.c", "mi8_lx_irq_lines", "bool", "uint32_t *first", "NULL", "false", "radio"),
            ("mi8_rproc.c", "lx_os_wlfw_enable", "int", "const void *cfg, int mode", "(void *)1, 1", "-ENXIO", "radio"),
            ("mi8_rproc.c", "lx_os_wlfw_wait_ready", "int", "void (*ready)(void *), void *arg", "NULL, (void *)1", "-ENXIO", "radio"),
            ("mi8_rproc.c", "mi8_lx_firmware", "int", "const char *name, const void **data, unsigned long *size", "(void *)1, (void *)1, (void *)1", "ENXIO", "radio"),
            ("mi8_rproc.c", "mi8_lx_turn", "void", "void", "", None, "radio"),
            ("mi8_rproc.c", "mi8_lx_start_thread", "void", "void *parameter, int wr", "NULL, 0", None, "radio"),
            ("mi8_rproc.c", "mi8_lx_ready_thread", "void", "void *parameter, int wr", "NULL, 0", None, "radio"),
            ("mi8_rproc.c", "mi8_rproc_audio_smmu_begin", "void *", "void", "", "NULL", "audio"),
            ("mi8_audio_smmu.c", "mi8_audio_smmu_run", "void", "unsigned step", "99", None, "audio"),
            ("mi8_audio_smmu.c", "mi8_audio_smmu_begin", "void *", "void", "", "NULL", "audio"),
            ("mi8_audio.c", "mi8_audio_run", "bool", "const void *cfg, bool (*alive)(void *), void *ctx", "(void *)1, NULL, (void *)1", "false", "audio"),
            ("mi8_audio.c", "mi8_audio_run_afe", "bool", "const void *cfg, bool (*alive)(void *), void *ctx, const void *pins", "(void *)1, NULL, NULL, (void *)1", "false", "audio"),
            ("mi8_audio.c", "mi8_audio_run_play", "bool", "const void *cfg, bool (*alive)(void *), void *ctx, const void *pins, const void *memory_ops, uint64_t until, unsigned step, bool (*fatal)(void *)", "(void *)1, NULL, NULL, (void *)1, (void *)1, 1, 99, NULL", "false", "audio"),
        ]
        harness = '''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "peripheral.h"
static struct hakios_board test_board;
static const struct hakios_board *selected;
const struct hakios_board *hakios_board(void) { return selected; }
static unsigned terminated;
static bool rproc_stopping, mi8_lx_start_alive, mi8_lx_ready_alive;
static bool wl_fw_ready = true; /* readiness must never override disabled board admission */
static void *current_thread(void) { return NULL; }
static void thread_terminate(void *thread) { (void)thread; ++terminated; }
'''
        calls = []
        for file, name, result, params, args, expected, policy in cases:
            source = (ROOT / "drivers/board" / file).read_text()
            match = re.search(r"\b" + name + r"\([^;]*?\)\s*\{", source)
            self.assertIsNotNone(match, name)
            body = source[match.end():]
            # Ignore comments and the native-only conditional at the entrance.
            body = re.sub(r"^\s*(?:/\*.*?\*/\s*|#ifndef MI8_GLINK_HOST_TEST\s*)*", "", body, count=1, flags=re.S)
            predicate = ("hakios_wcn3990_startup_ready" if policy == "radio" else
                         "hakios_mi8_audio_startup_ready")
            self.assertRegex(body, r"^if\s*\(\s*!" + predicate, name)
            if "thread" in name:
                prefix = body[:body.index("}") + 1]
            else:
                prefix = body[:body.index(";") + 1]
            harness += f"\nstatic {result} {name}({params}) {{\n{prefix}\nabort();\n}}\n"
            call = f"{name}({args})"
            calls.append(f"assert({call} == {expected});" if expected is not None else call + ";")
        harness += "\nint main(void) { for (unsigned board=0; board<2; ++board) {\n"
        harness += "selected = board ? &test_board : NULL;\n"
        harness += "\n".join(calls)
        harness += "\n} assert(terminated == 4); assert(!rproc_stopping && !mi8_lx_start_alive && !mi8_lx_ready_alive); return 0; }\n"
        with tempfile.TemporaryDirectory(prefix="imported-gates-") as tmp:
            c = Path(tmp) / "gates.c"
            binary = Path(tmp) / "gates"
            c.write_text(harness)
            subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                            "-Werror", "-Wno-unused-parameter", "-I" + str(ROOT / "drivers/board"),
                            *os.environ.get("GPU_TEST_FLAGS", "").split(), str(c), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
