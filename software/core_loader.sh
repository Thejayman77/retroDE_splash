#!/bin/bash
# ============================================================================
# core_loader.sh — RetroDE FPGA Core Loader
# ============================================================================
# Loads an FPGA core at runtime via DT overlay + FPGA manager.
# Handles stopping userspace, unloading previous fabric, loading new core.
#
# Usage:
#   sudo ./core_loader.sh load <core.rbf>     Load a core RBF
#   sudo ./core_loader.sh unload              Unload current fabric
#   sudo ./core_loader.sh status              Show current state
#   sudo ./core_loader.sh run <core.rbf> <game.rom>  Load core + launch game
#
# Examples:
#   sudo ./core_loader.sh load /home/terasic/cores/nes.core.rbf
#   sudo ./core_loader.sh run /home/terasic/cores/nes.core.rbf /home/terasic/testROMs/Metroid.nes
# ============================================================================

set -e

OVERLAY_NAME="fpga_load"
OVERLAY_PATH="/sys/kernel/config/device-tree/overlays/${OVERLAY_NAME}"
FIRMWARE_DIR="/lib/firmware"
FPGA_STATE="/sys/class/fpga_manager/fpga0/state"

die() { echo "ERROR: $*" >&2; exit 1; }
info() { echo ":: $*"; }

# ---------------------------------------------------------------
# Stop userspace bridge clients
# ---------------------------------------------------------------
stop_userspace() {
    # Post-Option-B: input_daemon is no longer used in the retrodesd flow
    # (evdev handling is now a thread inside retrodesd). We still kill it
    # here in case it was started manually for diagnostics.
    local stopped=0
    for proc in coremgr input_daemon nes_loader a2600_loader gb_loader retrodesd; do
        if killall "$proc" 2>/dev/null; then
            info "Stopped $proc"
            stopped=1
        fi
    done
    if [ $stopped -eq 1 ]; then
        sleep 0.5
    fi
}

# ---------------------------------------------------------------
# Unload current fabric overlay
# ---------------------------------------------------------------
unload_overlay() {
    if [ -d "$OVERLAY_PATH" ]; then
        info "Removing existing overlay..."
        rmdir "$OVERLAY_PATH" || die "Failed to remove overlay (fabric may be busy)"
        # FPGA manager needs time to fully release after overlay removal
        sleep 2
        info "Overlay removed"
    fi
}

# ---------------------------------------------------------------
# Load a core RBF via DT overlay
# ---------------------------------------------------------------
load_core() {
    local rbf_path="$1"
    [ -f "$rbf_path" ] || die "RBF not found: $rbf_path"

    local rbf_name
    rbf_name=$(basename "$rbf_path")

    # Copy RBF to firmware search path
    if [ "$(readlink -f "$rbf_path")" != "$(readlink -f "${FIRMWARE_DIR}/${rbf_name}")" ]; then
        cp "$rbf_path" "${FIRMWARE_DIR}/${rbf_name}"
        info "Copied $rbf_name to $FIRMWARE_DIR"
    fi

    # Create and compile overlay DTS
    local tmp_dts tmp_dtbo
    tmp_dts=$(mktemp /tmp/fpga_XXXXXX.dts)
    tmp_dtbo=$(mktemp /tmp/fpga_XXXXXX.dtbo)

    cat > "$tmp_dts" << EOF
/dts-v1/;
/plugin/;

/{
    fragment@0 {
        target-path = "/fpga-region";
        __overlay__ {
            firmware-name = "${rbf_name}";
        };
    };
};
EOF

    dtc -O dtb -o "$tmp_dtbo" "$tmp_dts" 2>/dev/null
    rm -f "$tmp_dts"

    # Apply overlay
    info "Loading $rbf_name..."
    mkdir "$OVERLAY_PATH"
    cat "$tmp_dtbo" > "${OVERLAY_PATH}/dtbo"
    rm -f "$tmp_dtbo"

    # Verify
    local status
    status=$(cat "${OVERLAY_PATH}/status" 2>/dev/null || echo "unknown")
    local fpga_state
    fpga_state=$(cat "$FPGA_STATE" 2>/dev/null || echo "unknown")

    if [ "$status" = "applied" ]; then
        info "Fabric loaded successfully (fpga0: $fpga_state)"
    else
        die "Overlay status: $status (fpga0: $fpga_state) — check dmesg"
    fi
}

# ---------------------------------------------------------------
# Show status
# ---------------------------------------------------------------
show_status() {
    echo "FPGA manager: $(cat "$FPGA_STATE" 2>/dev/null || echo 'N/A')"
    if [ -d "$OVERLAY_PATH" ]; then
        echo "Overlay:      $(cat "${OVERLAY_PATH}/status" 2>/dev/null || echo 'N/A')"
    else
        echo "Overlay:      not loaded"
    fi
    # Check running userspace
    for proc in coremgr input_daemon; do
        if pgrep -x "$proc" >/dev/null 2>&1; then
            echo "$proc:   running (pid $(pgrep -x "$proc"))"
        fi
    done
}

# ---------------------------------------------------------------
# Main
# ---------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "Must run as root"

case "${1:-}" in
    load)
        [ -n "${2:-}" ] || die "Usage: $0 load <core.rbf>"
        stop_userspace
        unload_overlay
        load_core "$2"
        ;;
    unload)
        stop_userspace
        unload_overlay
        info "Fabric unloaded"
        ;;
    status)
        show_status
        ;;
    run)
        [ -n "${2:-}" ] || die "Usage: $0 run <core.rbf> <game.rom>"
        [ -n "${3:-}" ] || die "Usage: $0 run <core.rbf> <game.rom>"
        stop_userspace
        unload_overlay
        load_core "$2"
        info "Launching game: $3"
        # Start input daemon in background
        if [ -x /home/terasic/input_daemon ]; then
            /home/terasic/input_daemon &
            info "Started input_daemon (pid $!)"
        fi
        # Launch coremgr (foreground — Ctrl+C to stop)
        if [ -x /home/terasic/coremgr ]; then
            exec /home/terasic/coremgr "$3"
        else
            die "coremgr not found at /home/terasic/coremgr"
        fi
        ;;
    *)
        echo "Usage: $0 {load|unload|status|run} [args...]"
        echo ""
        echo "  load <core.rbf>              Load FPGA fabric"
        echo "  unload                       Unload current fabric"
        echo "  status                       Show FPGA and process state"
        echo "  run <core.rbf> <game.rom>    Load core + launch game"
        exit 1
        ;;
esac
