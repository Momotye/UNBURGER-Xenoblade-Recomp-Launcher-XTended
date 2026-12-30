#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Compile and run the baseline and FMA flags on fused edge cases.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PYTHONDONTWRITEBYTECODE=1 python3 -B "$HERE/cpu_compiler_probe.py"
