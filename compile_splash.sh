#!/bin/bash
# ============================================================================
# compile_splash.sh - Full splash core compile: Synthesis -> Fit -> STA -> ASM
# ============================================================================
# Usage: ./compile_splash.sh [clean]
#   clean - remove output_files before starting
# ============================================================================

set -e

PROJECT=retroDE_splash
# Resolve paths relative to the script's location so the project tree can be
# placed anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Quartus binaries: honor QUARTUS_ROOTDIR (Quartus-standard env var), else PATH.
if [ -n "${QUARTUS_ROOTDIR:-}" ]; then
    QUARTUS="$QUARTUS_ROOTDIR/bin"
elif command -v quartus_sh >/dev/null 2>&1; then
    QUARTUS="$(dirname "$(command -v quartus_sh)")"
else
    echo "error: Quartus not found. Set QUARTUS_ROOTDIR or add quartus to PATH." >&2
    exit 1
fi

# U-Boot SPL hex: honor UBOOT_HEX env var, else look inside this project.
UBOOT_HEX="${UBOOT_HEX:-$SCRIPT_DIR/software/u-boot/spl/u-boot-spl-dtb.hex}"

cd "$SCRIPT_DIR"

if [ "${1:-}" = "clean" ]; then
    echo "=== Cleaning output_files ==="
    rm -rf output_files db incremental_db
fi

echo ""
echo "================================================================"
echo " Splash Core Compile - $(date)"
echo "================================================================"
echo ""

echo "=== [1/5] Synthesis ==="
time $QUARTUS/quartus_syn --read_settings_files=on --write_settings_files=off $PROJECT -c $PROJECT

echo ""
echo "=== [2/5] Fitter ==="
time $QUARTUS/quartus_fit --read_settings_files=on --write_settings_files=off $PROJECT -c $PROJECT

echo ""
echo "=== [3/5] Timing Analysis ==="
time $QUARTUS/quartus_sta $PROJECT -c $PROJECT

echo ""
echo "=== [4/5] Assembler ==="
time $QUARTUS/quartus_asm --read_settings_files=on --write_settings_files=off $PROJECT -c $PROJECT

echo ""
echo "=== [5/5] Generate RBF ==="
if [ ! -f "$UBOOT_HEX" ]; then
    echo "WARNING: u-boot hex not found at $UBOOT_HEX"
    echo "         Skipping manual RBF generation"
else
    SOF_FILE="output_files/${PROJECT}.sof"
    CORE_RBF="output_files/${PROJECT}.core.rbf"
    HPS_RBF="output_files/${PROJECT}.hps.rbf"

    if [ -f "$CORE_RBF" ] && [ -f "$HPS_RBF" ] && \
       [ "$CORE_RBF" -nt "$SOF_FILE" ] && [ "$HPS_RBF" -nt "$SOF_FILE" ]; then
        echo "RBF files are newer than SOF; keeping existing outputs"
    else
        rm -f "output_files/${PROJECT}.rbf" "$CORE_RBF" "$HPS_RBF"
        time $QUARTUS/quartus_pfg -c "$SOF_FILE" output_files/${PROJECT}.rbf \
            -o hps_path="$UBOOT_HEX" -o hps=on
    fi
fi

echo ""
echo "RBF files:"
ls -lh output_files/${PROJECT}.core.rbf output_files/${PROJECT}.hps.rbf 2>/dev/null || echo "(RBF files not found)"

echo ""
echo "================================================================"
echo " Done - $(date)"
echo "================================================================"

echo ""
echo "--- Timing Summary ---"
grep -A2 "Slack" output_files/${PROJECT}.sta.summary 2>/dev/null || echo "(no summary found)"
