#!/bin/bash
# PeerTalk Development Environment Setup
#
# Checks what is installed for each kind of build and records RETRO68_TOOLCHAIN and
# PEERTALK_DIR in ~/.bashrc. It installs no packages.
#
# A POSIX build needs only a C compiler, cmake and make. Classic Mac builds
# need Retro68, set up with Apple's Universal Interfaces (MacTCP.h and
# OpenTransport.h are not in the free multiversal ones).

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RETRO68_TOOLCHAIN="${RETRO68_TOOLCHAIN:-$HOME/Retro68-build/toolchain}"

echo "PeerTalk Development Setup"
echo "=========================="
echo ""

# ── Check core prerequisites ─────────────────────────────────────

check_tool() {
    if command -v "$1" &>/dev/null; then
        echo "  [ok] $1 ($(command -v "$1"))"
        return 0
    else
        echo "  [!!] $1 not found"
        return 1
    fi
}

ensure_bashrc_export() {
    local var_name="$1" var_value="$2"
    if ! grep -q "export ${var_name}=" "$HOME/.bashrc" 2>/dev/null; then
        echo "" >> "$HOME/.bashrc"
        echo "# Added by peertalk/setup.sh" >> "$HOME/.bashrc"
        echo "export ${var_name}=\"${var_value}\"" >> "$HOME/.bashrc"
        echo "  [ok] Added ${var_name} to ~/.bashrc"
    else
        echo "  [ok] ${var_name} already in ~/.bashrc"
    fi
}

echo "Checking prerequisites..."
MISSING=0
check_tool gcc || MISSING=1
check_tool cmake || MISSING=1
check_tool make || MISSING=1
check_tool python3 || MISSING=1

if [ "$MISSING" -eq 1 ]; then
    echo ""
    echo "Missing core tools. Install with:"
    echo "  sudo apt install build-essential cmake python3"
    exit 1
fi

# ── Check Retro68 (optional) ─────────────────────────────────────

echo ""
echo "Checking Retro68 cross-compiler (for Classic Mac builds)..."
CLASSIC=0
if [ -x "$RETRO68_TOOLCHAIN/bin/m68k-apple-macos-gcc" ]; then
    echo "  [ok] m68k-apple-macos-gcc"
    CLASSIC=1
    [ -x "$RETRO68_TOOLCHAIN/bin/powerpc-apple-macos-gcc" ] &&
        echo "  [ok] powerpc-apple-macos-gcc" ||
        echo "  [--] powerpc-apple-macos-gcc not found (PPC builds unavailable)"
    for header in MacTCP.h OpenTransport.h; do
        if [ -f "$RETRO68_TOOLCHAIN/universal/CIncludes/$header" ]; then
            echo "  [ok] $header"
        else
            echo "  [!!] $header not found: rebuild Retro68 with Apple's Universal Interfaces"
        fi
    done
else
    echo "  [--] not found at $RETRO68_TOOLCHAIN (POSIX builds only)"
    echo "       https://github.com/autc04/Retro68, or use docker/Dockerfile"
fi

# ── MCP server for real Macs (optional) ──────────────────────────

MCP_DIR="$SCRIPT_DIR/.claude/mcp-servers/classic-mac-hardware"
echo ""
echo "Checking MCP server (only to drive real Macs)..."
if [ -f "$MCP_DIR/server.py" ]; then
    echo "  [ok] server.py"
    command -v uv >/dev/null || echo "  [--] uv not found: https://docs.astral.sh/uv/"
    [ -f "$MCP_DIR/machines.json" ] || echo "  [--] no machines.json yet"
else
    echo "  [--] not installed, see https://github.com/matthewdeaves/classic-mac-hardware-mcp"
fi

# ── Environment variables ────────────────────────────────────────

echo ""
echo "Checking environment..."
if [ "$CLASSIC" -eq 1 ]; then
    ensure_bashrc_export "RETRO68_TOOLCHAIN" "$RETRO68_TOOLCHAIN"
fi
ensure_bashrc_export "PEERTALK_DIR" "$SCRIPT_DIR"

# ── Summary ──────────────────────────────────────────────────────

echo ""
echo "=========================="
echo "Setup complete!"
echo ""
echo "  # POSIX build"
echo "  cmake -B build && cmake --build build"
if [ "$CLASSIC" -eq 1 ]; then
    echo ""
    echo "  # Classic Mac builds: see docs/building.md"
fi
