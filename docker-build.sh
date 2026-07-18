#!/usr/bin/env bash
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

# ── Defaults ────────────────────────────────────────────
TAG="3dtiles:latest"
NO_CACHE=false
VERIFY=true

# ── Parse arguments ────────────────────────────────────
while [[ $# -gt 0 ]]; do
    case "$1" in
        --tag)       TAG="$2"; shift 2 ;;
        --no-cache)  NO_CACHE=true; shift ;;
        --no-verify) VERIFY=false; shift ;;
        -h|--help)
            echo "Usage: $0 [OPTIONS]"
            echo ""
            echo "Options:"
            echo "  --tag TAG       Docker image tag (default: 3dtiles:latest)"
            echo "  --no-cache      Build without Docker cache"
            echo "  --no-verify     Skip verification after build"
            echo "  -h, --help      Show this help"
            exit 0
            ;;
        *) error "Unknown option: $1" ;;
    esac
done

# ── Check prerequisites ────────────────────────────────
command -v docker >/dev/null 2>&1 || error "Docker is not installed."

# ── Build ───────────────────────────────────────────────
BUILD_ARGS=(--platform linux/amd64 -t "$TAG")
$NO_CACHE && BUILD_ARGS+=(--no-cache)

info "Building Docker image: $TAG"
info "docker build ${BUILD_ARGS[*]} ."
docker build "${BUILD_ARGS[@]}" .

info "Image built: $TAG"

# ── Verify ──────────────────────────────────────────────
if $VERIFY; then
    info "Verifying image..."
    docker run --rm "$TAG" --help
    info "Verification passed."
fi

info "Done. Run with:"
info "  docker run --rm -v /path/to/data:/data $TAG -f osgb -i /data/input -o /data/output"
