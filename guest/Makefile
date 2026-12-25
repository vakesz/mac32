# 32-bit guest libraries, linked against a stub i386 libSystem.
CC = clang
LLVM ?= $(HOME)/Developer/mac32-deps/llvm-project
export LLVM
CCTOOLS ?= $(HOME)/Developer/mac32-deps/cctools-port
LD64 = $(CCTOOLS)/cctools/ld64/src/ld/ld
CFLAGS = -target i386-apple-macos10.6 -O2 -fno-stack-protector -fno-builtin -Wall
LDFLAGS = -dynamiclib -nostdlib -Wl,-w
STUB = tbd

# The linker of Xcode 27 no longer knows i386. Then Apple's older ld64 links, built
# from source by tools/get-ld64.sh.
ifneq ($(shell echo 'int x;' | $(CC) -target i386-apple-macos10.6 -x c -dynamiclib -nostdlib -o /dev/null - 2>/dev/null && echo yes),yes)
LDFLAGS += --ld-path=$(LD64)
STUB = dylib
endif
LINK = $(CC) $(CFLAGS) $(LDFLAGS)

all: selftest.dylib libmac32rt.dylib libmac32cxx.dylib libmac32cxx2.dylib libmac32ios.dylib extest.dylib

selftest.dylib: selftest.c libSystem.$(STUB)
	$(LINK) $^ -o $@

libmac32rt.dylib: rt.c rtstring.c objcexc.c setjmp.s tlv.s libSystem.$(STUB)
	$(LINK) -install_name /usr/lib/libmac32rt.dylib $^ -o $@

# LLVM libc++ for programs linked against /usr/lib/libc++.1.dylib
libmac32cxx2.dylib: cxxrt/build-libcxx.sh libSystem.$(STUB)
	cxxrt/build-libcxx.sh
	$(CC)++ -target i386-apple-macos10.7 $(LDFLAGS) -Wl,-undefined,dynamic_lookup \
	  -Wl,-not_for_dyld_shared_cache -install_name /usr/lib/libmac32cxx2.dylib \
	  $$(cat cxxrt/obj/cxx/list) libSystem.$(STUB) -o $@

# GCC 4-shaped iostreams (cin/cout, string and file streams); the string
# members and the rest of libc come from the other images at load time
libmac32ios.dylib: iostream.cpp libSystem.$(STUB)
	$(CC)++ -target i386-apple-macos10.7 -O2 -std=c++17 -nostdinc++ -fno-stack-protector -fexceptions -frtti -Wall \
	  $(LDFLAGS) -Wl,-undefined,dynamic_lookup -Wl,-not_for_dyld_shared_cache -install_name /usr/lib/libmac32ios.dylib \
	  iostream.cpp libSystem.$(STUB) -o $@

# LLVM libunwind + libc++abi for the guest (C++ exceptions, RTTI, dynamic_cast)
libmac32cxx.dylib: cxxrt/build.sh cxxrt/libSystem.$(STUB)
	cxxrt/build.sh
	$(CC) -target i386-apple-macos10.7 $(LDFLAGS) -install_name /usr/lib/libmac32cxx.dylib \
	  cxxrt/obj/*.o cxxrt/libSystem.$(STUB) -o $@

extest.dylib: extest.cpp libmac32cxx.dylib cxxrt/libSystem.$(STUB)
	$(CC)++ -target i386-apple-macos10.7 -O1 -fno-stack-protector -fexceptions -frtti -nostdinc++ \
	  -I$(LLVM)/libcxxabi/include $(LDFLAGS) \
	  extest.cpp libmac32cxx.dylib cxxrt/libSystem.$(STUB) -o $@

# That ld64 reads no .tbd files (it would take Apple's TAPI library), so it gets the
# same names in a small library. "exit-asm.o" is the name ld64 lets through for a
# library that does not link with libSystem, which this one stands in for.
%.dylib: %.tbd | $(LD64)
	grep -oE 'dyld_stub_binder|_[A-Za-z0-9_$$]+' $< | awk '{ printf ".globl \"%s\"\n\"%s\": .long 0\n", $$0, $$0 }' | \
	  $(CC) -target i386-apple-macos10.6 -x assembler -c - -o $*-exit-asm.o
	$(LD64) -arch i386 -dylib -macosx_version_min 10.6 -install_name /usr/lib/libSystem.B.dylib $*-exit-asm.o -o $@

$(LD64):
	@[ -x $@ ] || { echo "error: this Xcode cannot link 32-bit code; run tools/get-ld64.sh first" >&2; false; }

clean:
	rm -f *.dylib cxxrt/*.dylib

.PHONY: all clean
