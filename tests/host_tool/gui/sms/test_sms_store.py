# SPDX-License-Identifier: GPL-2.0-only
"""Shared SMS TOML records, service inbox import and merged storage."""

from __future__ import annotations

from pathlib import Path

from tests import ROOT
from tests.c_harness import compile_c
from tests.process import run_process


def test_sms_storage_and_sync(tmp_path: Path) -> None:
    """TOML records round-trip and service messages import without duplicates."""
    executable = tmp_path / "fplinux-sms-store-test"
    compile_c(
        executable,
        [
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(ROOT / "include/fplinux"),
            str(Path(__file__).with_name("fplinux-sms-store-test.c")),
            str(ROOT / "lib/fplinux-shared/fplinux-sms.c"),
        ],
        name="compile SMS storage harness",
    )
    run_process(
        [str(executable), str(tmp_path)],
        name="run SMS storage harness",
        timeout=30,
        check=True,
    )
