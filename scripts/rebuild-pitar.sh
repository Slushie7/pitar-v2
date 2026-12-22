#!/usr/bin/env bash
# Rebuilds PiPedal with Pitar's patches. See "Updating or Rebuilding Pitar" and "Cross-Compiling
# on a PC" in README.md.
#
# Usage: rebuild-pitar.sh [--patch-only] [--cross]
#   --patch-only  Revert and re-apply the Pitar patches (switching release first if you choose to),
#                 then stop. The build directory is left alone and nothing is built.
#   --cross       Build on an x86-64 Debian 13 PC for the Raspberry Pi 5 (arm64), using the
#                 toolchain file in scripts/cmake/, and package the result as a .deb to copy to
#                 the Pi. Without it, the script builds natively on the Pi with init.sh and mk.sh.
#
# WARNING: this script is destructive. It reverts every local change in ~/pipedal (git restore .)
# and deletes the untracked files under ~/pipedal/src (the copied Pitar sources), in every mode.
# A full rebuild also deletes ~/pipedal/build. Don't keep your own edits in ~/pipedal.
set -euo pipefail

usage() { echo "Usage: $(basename "$0") [--patch-only] [--cross]"; }

PATCH_ONLY=false
CROSS=false
PITAR_DEBUG=false
for arg in "$@"; do
    case "$arg" in
        --patch-only) PATCH_ONLY=true ;;
        --cross) CROSS=true ;;
        --pitar-debug) PITAR_DEBUG=true ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Error: unknown option '$arg'" >&2; usage >&2; exit 2 ;;
    esac
done

PIPEDAL_DIR="$HOME/pipedal"
PITAR_DIR="$HOME/pitar-v2"
# The patch script and its command are kept separate: quoting "patch_pipedal.py -patch" as one
# word makes python3 look for a file with that whole name, and the patch step always fails.
PATCH_SCRIPT="$PITAR_DIR/scripts/patch_pipedal.py"
PATCH_CMD="-patch"
if [[ "$PITAR_DEBUG" == "true" ]]; then
    PATCH_CMD+=" -pitar-debug"
fi
REMOTE="origin"        # the rerdavies/pipedal remote
TAG_PATTERN="v*"       # release tags look like v2.0.111
TOOLCHAIN_FILE="$PITAR_DIR/scripts/cmake/aarch64-rpi5.cmake"

step() { printf '\n=== %s ===\n' "$1"; }
fail() { echo "Error: $*" >&2; exit 1; }

# --- Checks that cost nothing and can't change anything ---
# Done first, so a missing prerequisite stops the script before the build directory and the
# patched sources are deleted.
[[ -f "$PATCH_SCRIPT" ]] || fail "$PATCH_SCRIPT not found. Clone Pitar to $PITAR_DIR first."

# The build checks are skipped in patch-only mode, which doesn't build anything.
if [[ "$PATCH_ONLY" == false ]]; then
    # PiPedal's CMake configuration fails without lgpio in /usr/local
    if [[ ! -f /usr/local/lib/liblgpio.so || ! -f /usr/local/include/lgpio.h ]]; then
        fail "lgpio is not installed in /usr/local. Build and install it first" \
             "(README: setup section 6 on the Pi, or \"Cross-Compiling on a PC\" step 4)."
    fi

    if [[ "$CROSS" == true ]]; then
        [[ "$(uname -m)" == "x86_64" ]] || \
            fail "--cross is for building on an x86-64 PC. On the Pi, run the script without it."
        [[ -f "$TOOLCHAIN_FILE" ]] || fail "toolchain file $TOOLCHAIN_FILE not found."
        command -v aarch64-linux-gnu-g++ > /dev/null || \
            fail "the arm64 cross compiler is missing (sudo apt install crossbuild-essential-arm64)."
        aarch64-linux-gnu-readelf -h /usr/local/lib/liblgpio.so 2> /dev/null | grep -q AArch64 || \
            fail "/usr/local/lib/liblgpio.so is not an arm64 library. Cross-build lgpio first" \
                 "(README: \"Cross-Compiling on a PC\", step 4)."
        # PiPedal runs one program it builds (processcopyrights) during the build, so arm64
        # programs must be able to run here through qemu.
        probe="$(mktemp)"
        if ! echo 'int main(void){return 0;}' | aarch64-linux-gnu-gcc -x c - -o "$probe" 2> /dev/null \
           || ! "$probe" 2> /dev/null; then
            rm -f "$probe"
            fail "this PC can't run arm64 programs (sudo apt install qemu-user-binfmt)."
        fi
        rm -f "$probe"
    fi
fi

cd "$PIPEDAL_DIR"

# --- Update check (asked up front, so you can walk away once it starts) ---
step "Checking for a newer PiPedal release"

current_tag="$(git describe --tags --exact-match HEAD 2>/dev/null || true)"
target_tag=""

if ! git fetch --tags --quiet "$REMOTE"; then
    echo "Warning: could not fetch tags from '$REMOTE'; skipping update check."
elif [[ -z "$current_tag" ]]; then
    echo "HEAD ($(git rev-parse --short HEAD)) is not on a tag; skipping update check."
else
    # Highest tag by version order. versionsort.suffix=- makes "v2.0.111-rc1"
    # sort *before* "v2.0.111" instead of after it ("v2.0.111" would take precedence).
    latest_tag="$(git -c versionsort.suffix=- for-each-ref \
        --sort=-version:refname --count=1 \
        --format='%(refname:short)' "refs/tags/$TAG_PATTERN")"

    echo "Current: $current_tag"
    echo "Latest:  ${latest_tag:-<none found>}"

    if [[ -n "$latest_tag" && "$latest_tag" != "$current_tag" ]]; then
        read -r -p "A newer PiPedal release is available. Switch to $latest_tag? [y/N] " answer || answer=""
        if [[ "$answer" =~ ^[Yy]([Ee][Ss])?$ ]]; then
            target_tag="$latest_tag"
        else
            echo "Staying on $current_tag."
        fi
    else
        echo "Already on the latest release."
    fi
fi

# --- Rebuild ---
step "Reverting patches"
git restore .
git clean -fd -- src/

if [[ -n "$target_tag" ]]; then
    # Set before the checkout, so a failure in the checkout or the submodule update also prints
    # the way back. From here on, any failing command (most likely the patch script not matching
    # the new sources) prints how to return to the old tag before the script exits.
    trap 'printf "\nFailed after starting the switch to %s. To go back to %s:\n  cd %s && git restore . && git checkout %s && git submodule update --init --recursive\n" \
        "$target_tag" "$current_tag" "$PIPEDAL_DIR" "$current_tag"' ERR

    step "Checking out $target_tag (was $current_tag)"
    git -c advice.detachedHead=false checkout --quiet "$target_tag"
    git submodule update --init --recursive
    ./react-config
fi

step "Applying pitar patches"
python3 "$PATCH_SCRIPT" "$PATCH_CMD"

if [[ "$PATCH_ONLY" == true ]]; then
    trap - ERR
    step "Done (patch only)"
    echo "Sources patched; the build directory was left as it was and nothing was built."
    if [[ -n "$target_tag" ]]; then
        echo "You're now on $target_tag. Run this script without --patch-only for a full rebuild"
        echo "(the old build directory was configured for $current_tag)."
    elif [[ "$CROSS" == true ]]; then
        echo "Build with: cd $PIPEDAL_DIR && cmake --build build  (or run this script with --cross"
        echo "and without --patch-only)"
    else
        echo "Build with: cd $PIPEDAL_DIR && ./mk.sh  (or run this script without --patch-only)"
    fi
    exit 0
fi

# Done only after patching succeeds, so a failed or declined patch step keeps the old build
step "Removing build directory"
rm -rf build

if [[ "$CROSS" == false ]]; then
    step "Running init.sh"
    ./init.sh

    step "Running mk.sh"
    ./mk.sh

    trap - ERR
    step "Done"
    echo "Install with: cd $PIPEDAL_DIR && sudo ./install.sh"
    exit 0
fi

# --- Cross build (--cross) ---
# The same configuration init.sh makes (no build type: PiPedal then uses -O3 -ffast-math -DNDEBUG),
# plus the toolchain file. The build directory must be ~/pipedal/build: PiPedal hard-codes it.
launcher=()
if command -v ccache > /dev/null; then
    launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi

step "Configuring the arm64 cross build"
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" "${launcher[@]}"

step "Building"
cmake --build build

step "Packaging the .deb"
# DEB_HOST_ARCH tells dpkg-shlibdeps (run by CPack to work out the package's dependencies) to
# read the binaries with the arm64 objdump and look for their libraries among the :arm64 packages.
DEB_HOST_ARCH=arm64 ./makePackage.sh

trap - ERR
step "Done"
deb="$(find build -maxdepth 1 -name 'pipedal_*_arm64.deb' -printf '%T@ %p\n' | sort -n | tail -1 | cut -d' ' -f2-)"
[[ -n "$deb" ]] || fail "the build finished, but no build/pipedal_*_arm64.deb was found."
echo "Package: $PIPEDAL_DIR/$deb"
echo "Copy it to the Pi and install it there (README: \"Cross-Compiling on a PC\", step 7):"
echo "  scp $PIPEDAL_DIR/$deb pitar@pitar:~/"
echo "  ssh -t pitar@pitar 'sudo apt install --reinstall ./$(basename "$deb")'"
