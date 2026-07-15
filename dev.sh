#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

# ── Colors ──────────────────────────────────────────────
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
    command -v g++    >/dev/null 2>&1 || missing+=("g++ (build-essential)")
    command -v make   >/dev/null 2>&1 || missing+=("make")

    # vcpkg
    if [ -z "${VCPKG_ROOT:-}" ]; then
        if [ -d "$HOME/vcpkg" ]; then
            export VCPKG_ROOT="$HOME/vcpkg"
        else
            missing+=("vcpkg (set VCPKG_ROOT or install to ~/vcpkg)")
        fi
    fi

    # System libs and build tools (check via dpkg)
    local sys_missing=()
    for pkg in \
        libgl1-mesa-dev libglu1-mesa-dev libx11-dev libxrandr-dev libxi-dev libxxf86vm-dev \
        autoconf autoconf-archive automake libtool pkg-config \
        zip unzip tar curl linux-libc-dev; do
        dpkg -s "$pkg" >/dev/null 2>&1 || sys_missing+=("$pkg")
    done

    if [ ${#missing[@]} -gt 0 ]; then
        error "Missing tools: ${missing[*]}"
    fi

    if [ ${#sys_missing[@]} -gt 0 ]; then
        warn "Missing system packages: ${sys_missing[*]}"
        info "Install with:  sudo apt-get install -y ${sys_missing[*]}"
        error "Please install the above packages first."
    fi

    info "VCPKG_ROOT=$VCPKG_ROOT"
    info "Rust $(rustc --version) | CMake $(cmake --version | head -1)"
}

# ── Init submodules ────────────────────────────────────
ensure_submodules() {
    local need_init=false
    for dir in thirdparty/ufbx thirdparty/base64; do
        if [ ! -f "$dir/.git" ] && [ ! -d "$dir/.git" ]; then
            need_init=true
            break
        fi
    done
    if $need_init; then
        info "Initializing git submodules..."
        git submodule update --init --recursive
    fi
}

# ── Parse arguments ────────────────────────────────────
RELEASE=false
CLEAN=false
DIAG=false
CARGO_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --release)  RELEASE=true ;;
        --clean)    CLEAN=true ;;
        --diag)     DIAG=true ;;
        *)          CARGO_ARGS+=("$arg") ;;
    esac
done

# ── Main ───────────────────────────────────────────────
check_deps
ensure_submodules

if $CLEAN; then
    info "Cleaning build artifacts..."
    cargo clean
fi

BUILD_CMD="cargo build"
if $RELEASE; then
    BUILD_CMD="$BUILD_CMD --release"
fi
if $DIAG; then
    BUILD_CMD="$BUILD_CMD -vv"
fi

if [ ${#CARGO_ARGS[@]} -gt 0 ]; then
    BUILD_CMD="$BUILD_CMD ${CARGO_ARGS[*]}"
fi

info "Running: $BUILD_CMD"
if $DIAG; then
    info "Diagnostic mode: output also saved to build.log"
    eval "$BUILD_CMD" 2>&1 | tee build.log
else
    eval "$BUILD_CMD"
fi

info "Build complete. Binary at: target/$($RELEASE && echo release || echo debug)/_3dtile"
