#!/usr/bin/env bash
# Windows Build Script
# Run this in Git Bash (or MSYS2) on Windows with MSVC, CMake, Rust, vcpkg installed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; exit 1; }

# ── Check prerequisites ────────────────────────────────
check_deps() {
    local missing=()

    command -v rustc  >/dev/null 2>&1 || missing+=("rustc (Rust toolchain)")
    command -v cargo  >/dev/null 2>&1 || missing+=("cargo (Rust toolchain)")
    command -v cmake  >/dev/null 2>&1 || missing+=("cmake")

    # vcpkg
    if [ -z "${VCPKG_ROOT:-}" ]; then
        if [ -d "$HOME/vcpkg" ]; then
            export VCPKG_ROOT="$HOME/vcpkg"
        elif [ -d "C:/vcpkg" ]; then
            export VCPKG_ROOT="C:/vcpkg"
        elif [ -d "/c/vcpkg" ]; then
            export VCPKG_ROOT="/c/vcpkg"
        else
            missing+=("vcpkg (set VCPKG_ROOT)")
        fi
    fi

    # MSVC check (cl.exe should be in PATH from Developer Command Prompt)
    if ! command -v cl.exe >/dev/null 2>&1 && ! command -v cl >/dev/null 2>&1; then
        warn "MSVC (cl.exe) not found in PATH."
        warn "Run this script from a 'Developer Command Prompt for VS' or 'x64 Native Tools Command Prompt'."
        warn "Or run: vcvarsall.bat x64  (before running this script)"
    fi

    if [ ${#missing[@]} -gt 0 ]; then
        error "Missing tools: ${missing[*]}"
    fi

    info "VCPKG_ROOT=$VCPKG_ROOT"
    info "Rust $(rustc --version)"
    cmake --version | head -1
}

# ── Parse arguments ────────────────────────────────────
RELEASE=true
CLEAN=false
PACKAGE=true

for arg in "$@"; do
    case "$arg" in
        --debug)      RELEASE=false ;;
        --clean)      CLEAN=true ;;
        --no-package) PACKAGE=false ;;
        -h|--help)
            echo "Usage: $0 [OPTIONS]"
            echo ""
            echo "Options:"
            echo "  --debug       Build in debug mode (default: release)"
            echo "  --clean       Run cargo clean first"
            echo "  --no-package  Skip packaging step"
            echo "  -h, --help    Show this help"
            echo ""
            echo "Prerequisites:"
            echo "  - Visual Studio with C++ workload (MSVC)"
            echo "  - CMake 3.22+"
            echo "  - Rust stable toolchain"
            echo "  - vcpkg (set VCPKG_ROOT)"
            echo ""
            echo "Run from 'x64 Native Tools Command Prompt' or ensure cl.exe is in PATH."
            exit 0
            ;;
        *) error "Unknown option: $1" ;;
    esac
done

# ── Main ───────────────────────────────────────────────
check_deps

if $CLEAN; then
    info "Cleaning build artifacts..."
    cargo clean
fi

# Build
BUILD_CMD="cargo build --release"
$RELEASE || BUILD_CMD="cargo build"

export VCPKG_HAS_BEEN_INSTALLED=1

info "Running: $BUILD_CMD"
eval "$BUILD_CMD"

# Determine binary path
PROFILE="release"
$RELEASE && PROFILE="release" || PROFILE="debug"
BINARY="target/$PROFILE/_3dtile.exe"
test -f "$BINARY" || error "Binary not found: $BINARY"

info "Build complete: $BINARY"

# Package
if $PACKAGE; then
    info "Packaging..."
    RELEASE_DIR="release"
    mkdir -p "$RELEASE_DIR"
    cp "$BINARY" "$RELEASE_DIR/"
    cp -r "target/$PROFILE/gdal" "$RELEASE_DIR/" 2>/dev/null || warn "gdal/ not found"
    cp -r "target/$PROFILE/proj" "$RELEASE_DIR/" 2>/dev/null || warn "proj/ not found"
    cp -r "target/$PROFILE/osgPlugins-3.6.5" "$RELEASE_DIR/" 2>/dev/null || warn "osgPlugins-3.6.5/ not found"

    if command -v zip >/dev/null 2>&1 || command -v 7z >/dev/null 2>&1; then
        ZIP_NAME="_3dtile-windows-x86_64.zip"
        if command -v zip >/dev/null 2>&1; then
            (cd "$RELEASE_DIR" && zip -r "../$ZIP_NAME" .)
        else
            7z a "$ZIP_NAME" "./$RELEASE_DIR/*"
        fi
        info "Package created: $ZIP_NAME"
    else
        warn "zip/7z not found. Skipping archive creation."
        warn "Release files are in: $RELEASE_DIR/"
    fi
fi

info "Done."
