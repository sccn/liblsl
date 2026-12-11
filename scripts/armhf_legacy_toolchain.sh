#!/bin/bash
# Set up a cross toolchain that builds liblsl for 32-bit ARM hard-float devices with an old glibc
# (Ubuntu 14.04 "trusty", glibc 2.19, kernel >= 3.x), e.g. i.MX6/UDOO boards.
#
# Run it on Ubuntu 22.04 (x86_64) with g++-arm-linux-gnueabihf installed; newer Ubuntu releases
# build their armhf libstdc++ with 64-bit time_t and glibc >= 2.36 symbols that old devices lack.
#
#   scripts/armhf_legacy_toolchain.sh OUT
#   cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=OUT/toolchain.cmake -DCMAKE_BUILD_TYPE=Release
#
# What it does, all inside OUT:
#  1. sysroot/: glibc 2.19 and kernel headers from Ubuntu 14.04's armhf packages.
#  2. gcc/: a private copy of the cross compiler. Debian's cross gcc searches its own (new) glibc
#     in /usr/arm-linux-gnueabihf before --sysroot; the copy keeps only gcc's runtime and C++ headers
#     there, so glibc headers and libraries can only come from the sysroot.
#  3. Tells the copied libstdc++ headers that glibc 2.19 lacks the pthread *_clock* functions and
#     declares the pre-C++11 isinf/isnan.
#  4. libcompat.a: the two glibc symbols the static libstdc++ needs that glibc 2.19 doesn't have.
#  5. toolchain.cmake, linking libstdc++/libgcc statically and exporting only the lsl_* C API, so
#     the private libstdc++ never mixes with a host process's own (e.g. GCC 7's on Ubuntu 14.04,
#     whose std::random_device has a different layout): the result needs only glibc >= 2.17.
set -euo pipefail

OUT=$(realpath -m "${1:?usage: $0 OUT}")
T=arm-linux-gnueabihf
M=http://ports.ubuntu.com/ubuntu-ports
V=$($T-gcc -dumpversion)
mkdir -p "$OUT"

# 1. sysroot
S=$OUT/sysroot
rm -rf "$S" "$OUT/debs" && mkdir -p "$S" "$OUT/debs"
for pocket in trusty-updates trusty; do
	curl -fsSL "$M/dists/$pocket/main/binary-armhf/Packages.gz" | gunzip >>"$OUT/debs/Packages"
done
for p in libc6 libc6-dev linux-libc-dev; do
	f=$(awk -v p="$p" '$1=="Package:"{x=($2==p)} x&&$1=="Filename:"{print $2; exit}' "$OUT/debs/Packages")
	echo "sysroot: $f"
	curl -fsSL -o "$OUT/debs/$p.deb" "$M/$f"
	dpkg-deb -x "$OUT/debs/$p.deb" "$S"
done
# absolute symlinks (e.g. libm.so -> /lib/...) must resolve inside the sysroot
find "$S" -type l -lname '/*' | while read -r l; do
	ln -sfn "$(realpath -m --relative-to="$(dirname "$l")" "$S$(readlink "$l")")" "$l"
done

# 2. private compiler copy
G=$OUT/gcc
rm -rf "$G" && mkdir -p "$G/bin" "$G/lib/gcc-cross/$T" "$G/$T/include" "$G/$T/bin"
cp -a "/usr/lib/gcc-cross/$T/$V" "$G/lib/gcc-cross/$T/"
if [ -d "/usr/libexec/gcc-cross/$T/$V" ]; then
	mkdir -p "$G/libexec/gcc-cross/$T" && cp -a "/usr/libexec/gcc-cross/$T/$V" "$G/libexec/gcc-cross/$T/"
fi
for t in gcc g++ cpp; do cp -L "/usr/bin/$T-$t" "$G/bin/"; done
for f in /usr/$T/bin/*; do ln -s "/usr/bin/$T-$(basename "$f")" "$G/$T/bin/$(basename "$f")"; done
cp -a "/usr/$T/include/c++" "$G/$T/include/"

# 3. libstdc++ configuration for glibc 2.19
C=$(echo "$G/$T/include/c++/"*"/$T/bits/c++config.h")
sed -i -E \
	-e 's@^#define (_GLIBCXX_USE_PTHREAD_(COND_CLOCKWAIT|MUTEX_CLOCKLOCK|RWLOCK_CLOCKLOCK)) .*@/* \1: not in glibc 2.19 */@' \
	-e 's@^/\* #undef (_GLIBCXX_HAVE_OBSOLETE_IS(INF|NAN)) \*/@#define \1 1 /* glibc 2.19 */@' "$C"

CC="$G/bin/$T-gcc --sysroot=$S -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb"

# 4. compat shims, hidden so they never interpose on the host's own definitions
cat >"$OUT/compat.c" <<'EOF'
#include <errno.h>
#include <stddef.h>
#define HIDDEN __attribute__((visibility("hidden")))
/* glibc 2.32; 0 makes libstdc++ always use atomic reference counts */
HIDDEN char __libc_single_threaded = 0;
/* glibc 2.25; reported missing so std::random_device reads /dev/urandom, as it would on glibc 2.19 */
HIDDEN int getentropy(void *buf, size_t len) {
	(void)buf; (void)len;
	errno = ENOSYS;
	return -1;
}
EOF
$CC -O2 -fPIC -c "$OUT/compat.c" -o "$OUT/compat.o"
"/usr/bin/$T-ar" rcs "$OUT/libcompat.a" "$OUT/compat.o"

# 5. CMake toolchain file
FLAGS="-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb"
printf '{ global: lsl_*; local: *; };\n' >"$OUT/exports.map"
LINK="-static-libstdc++ -static-libgcc -Wl,--no-undefined"
# at the end of the link line, after the objects that need them
LIBS="$OUT/libcompat.a -ldl"
cat >"$OUT/toolchain.cmake" <<EOF
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)
set(CMAKE_SYSROOT $S)
set(CMAKE_C_COMPILER $G/bin/$T-gcc)
set(CMAKE_CXX_COMPILER $G/bin/$T-g++)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_C_FLAGS_INIT "$FLAGS")
set(CMAKE_CXX_FLAGS_INIT "$FLAGS")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "$LINK -Wl,--version-script=$OUT/exports.map")
set(CMAKE_EXE_LINKER_FLAGS_INIT "$LINK")
set(CMAKE_C_STANDARD_LIBRARIES_INIT "$LIBS")
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "$LIBS")
EOF
echo "toolchain: $OUT/toolchain.cmake (gcc $V, glibc $(basename "$S"/lib/$T/libc-*.so .so | cut -d- -f2))"
