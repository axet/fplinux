# SPDX-License-Identifier: GPL-2.0-only
"""SMS PDU decoding and inbox serialization over the shared C module."""

from __future__ import annotations

from pathlib import Path

from tests import ROOT
from tests.c_harness import compile_c
from tests.process import run_process


def test_sms_pdu_and_inbox_roundtrip(tmp_path: Path) -> None:
    """GSM-7, UCS-2 and 8-bit messages survive list parsing and inbox storage."""
    executable = tmp_path / "fplinux-sms-test"
    compile_c(
        executable,
        [
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(ROOT / "include/fplinux"),
            str(Path(__file__).with_name("fplinux-sms-test.c")),
            str(ROOT / "lib/fplinux-shared/fplinux-sms.c"),
        ],
        name="compile SMS harness",
    )
    run_process([str(executable)], name="run SMS harness", timeout=20, check=True)
