#!/bin/bash
# Build Apple's ld64 957.1 from source, to link the 32-bit libraries in guest/:
# the linker of Xcode 27 no longer knows i386. Apple publishes the source at
# https://github.com/apple-oss-distributions/ld64 (tag ld64-957.1); cctools-port
# makes it build outside Apple. It goes into ~/Developer/mac32-deps/cctools-port,
# or $CCTOOLS if set. An Xcode that still links i386 does not need it.
set -e
commit=7c795a0577400813459beed403ac1399197cd9a5
dest=${CCTOOLS:-$HOME/Developer/mac32-deps/cctools-port}
if echo 'int x;' | clang -target i386-apple-macos10.6 -x c -dynamiclib -nostdlib -o /dev/null - 2>/dev/null; then
	echo "this Xcode links i386 itself"; exit 0
fi
ld=$dest/cctools/ld64/src/ld/ld
if [ -x "$ld" ]; then echo "ld64 is already in $dest"; exit 0; fi
git init --quiet "$dest"
git -C "$dest" fetch --quiet --depth 1 https://github.com/tpoechtrager/cctools-port.git $commit
git -C "$dest" -c advice.detachedHead=false checkout --quiet $commit
cd "$dest/cctools"
log=$dest/build.log
if ! { ./configure --target=i386-apple-darwin11 --disable-lto-support && make -j"$(sysctl -n hw.ncpu)" -C ld64; } > "$log" 2>&1; then
	tail -20 "$log" >&2
	echo "ld64 did not build, see $log" >&2; exit 1
fi
echo "ld64 is in $ld"
