# Cross-compile for the Raspberry Pi 5 (64-bit Debian 13) from x86-64 Debian 13 with multiarch
# (:arm64) libraries. Use: cmake ... -DCMAKE_TOOLCHAIN_FILE=<this file>
# See "Cross-Compiling on a PC" in README.md.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

# Multiarch: the arm64 libraries live in /usr/lib/aarch64-linux-gnu
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)

# Programs CMake looks for (npm, git, ...) are the build machine's own
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

# Make pkg-config report the arm64 libraries, not the x86 ones
set(ENV{PKG_CONFIG_LIBDIR} "/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
