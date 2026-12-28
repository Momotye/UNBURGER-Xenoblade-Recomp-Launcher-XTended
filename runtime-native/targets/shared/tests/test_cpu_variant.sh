#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# CPU generated-code variant contract across all four native builders.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PYTHONDONTWRITEBYTECODE=1 python3 -B "$HERE/cpu_variant_contract.py"
