# Host: x86_64 (runs under Rosetta), pinned above 4 GB so the guest owns the low 4 GB.
CC = clang
WARN = -Wall -Wextra -Wshadow -Wimplicit-fallthrough -Wconditional-uninitialized -Wcast-qual
CFLAGS = -arch x86_64 -O1 -g $(WARN) -DGL_SILENCE_DEPRECATION
LDFLAGS = -arch x86_64 -liconv -lz -lcurl -framework Foundation -framework AppKit -framework Carbon \
          -framework IOKit -framework OpenGL -framework ApplicationServices -framework ImageIO -framework CFNetwork -framework SystemConfiguration -framework CoreText -framework AudioToolbox -framework CoreAudio -framework OpenAL -framework CoreVideo -framework UniformTypeIdentifiers -framework Carbon -framework Security -framework QuartzCore -framework CoreMIDI -framework AudioUnit -Wl,-pagezero_size,0x1000 -Wl,-no_pie -Wl,-image_base,0x200000000 \
          -Wl,-segaddr,__RESERVE,0x1000 -Wl,-segprot,__RESERVE,rwx,---
SRC = src/main.c src/lowmem.c src/cpu.c src/guestprof.c src/frames.c src/thunks.c src/libc.c src/format.c \
      src/pthread.c src/cxx.c src/libc2.c src/objc.m src/apple.m src/apple2.m src/legacy.m src/cg_thunks.c src/cf_thunks.c src/carbon_thunks.c src/patches.c src/sincos.c src/x87sse.c src/fastlibc.c src/srcfont.m src/quickdraw.m src/launcher.m src/gl_thunks.c src/gl_special.c src/gl_upload.c src/gl_lightmaps.c src/gl_batch.c src/libc3.c src/curl.c src/ats.m src/steam.c src/steam_ifaces.c src/zlib.c src/audio.c src/sndmgr.c src/openal.c src/macho.c src/textfix.c $(wildcard patches/*.c) src/tramp.s src/invoke.s src/reserve.s
OBJ = $(patsubst patches/%,build/patches/%.o,$(patsubst src/%,build/%.o,$(SRC)))

PRESENT = libmac32present.dylib

# One job for each fast core, unless -j is given. `clean` has to finish before a build starts.
ifeq ($(filter -j% --jobserver%,$(MAKEFLAGS))$(filter clean,$(MAKECMDGOALS)),)
MAKEFLAGS += -j$(shell sysctl -n hw.perflevel0.physicalcpu 2>/dev/null || sysctl -n hw.ncpu)
endif

all: mac32 guest app

guest:
	$(MAKE) -C guest

# The program has to stay at its fixed address, away from the low 4 GB, and only
# -no_pie does that. The linker calls it deprecated: hide that one line, keep the exit status.
NO_PIE_NOTE = 2> build/link.log; rc=$$?; grep -v 'no_pie.*deprecated' build/link.log >&2; exit $$rc
mac32: $(OBJ) $(PRESENT)
	@echo "$(CC) ... -o $@"
	@$(CC) $(LDFLAGS) $(OBJ) -weak_library $(PRESENT) -o $@ $(NO_PIE_NOTE)

# Stands in for two window server calls, which only a library can do (see the source).
$(PRESENT): src/present.c
	$(CC) -arch x86_64 -O2 $(WARN) -dynamiclib -install_name @executable_path/$@ \
	  -F/System/Library/PrivateFrameworks -weak_framework SkyLight $< -o $@
	codesign --force --sign - $@

# -MMD notes the headers each file includes, so a changed header rebuilds only those.
# An object with no note yet is rebuilt once. clang writes the note last, hence the touch.
# The assembly includes nothing.
DEPS = -MMD -MP -MF $(@:.o=.d)
build/%.s.o: src/%.s | build
	$(CC) $(CFLAGS) -c $< -o $@
build/%.o: src/% build/%.d | build
	$(CC) $(CFLAGS) $(DEPS) -c $< -o $@
	@touch $@

# The small library functions as 32-bit machine code.
src/fastlibc.h: guest/fastlibc.c tools/gen-fastlibc.py patches/bone_math.h patches/water.h $(wildcard third_party/arm/*.h)
	python3 tools/gen-fastlibc.py > /dev/null
build/fastlibc.c.o: src/fastlibc.h

build/patches/%.o: patches/% build/patches/%.d | build
	@mkdir -p build/patches
	$(CC) $(CFLAGS) $(DEPS) -c $< -o $@
	@touch $@

NOTES = $(patsubst %.o,%.d,$(filter-out %.s.o,$(OBJ)))
$(NOTES): ;
-include $(NOTES)

build:
	mkdir -p build build/patches

clean:
	rm -rf build mac32 $(PRESENT) $(APP) dist
	$(MAKE) -C guest clean

.PHONY: all guest clean

# Standalone parity test for patches/goldsrc_particles.c against the real
# i386 hw.dylib (runs the geometry fast path side by side with the
# originals and compares results bit-for-bit). Requires Rosetta 2 and
# Steam's Half-Life hw.dylib installed.
HW_DYLIB = $(HOME)/Library/Application Support/Steam/steamapps/common/Half-Life/hw.dylib
test-particles:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-particles.c src/tramp.s -o /private/tmp/mac32-test-goldsrc-particles
	codesign --force --sign - /private/tmp/mac32-test-goldsrc-particles
	arch -x86_64 /private/tmp/mac32-test-goldsrc-particles "$(HW_DYLIB)"
.PHONY: test-particles

# Runs the scoreboard avatar code of the real i386 client.dylib with a fake
# Steam, with and without patches/goldsrc_client.c.
CLIENT_DYLIB = $(HOME)/Library/Application Support/Steam/steamapps/common/Half-Life/cstrike/cl_dlls/client.dylib
test-avatar: | build
	@echo "clang ... -o mac32-test-goldsrc-avatar"
	@xcrun clang -arch x86_64 -O2 $(WARN) -Werror $(LDFLAGS) \
	  tools/test-goldsrc-avatar.c src/tramp.s src/reserve.s -o /private/tmp/mac32-test-goldsrc-avatar $(NO_PIE_NOTE)
	codesign --force --sign - /private/tmp/mac32-test-goldsrc-avatar
	arch -x86_64 /private/tmp/mac32-test-goldsrc-avatar "$(CLIENT_DYLIB)"
.PHONY: test-avatar

# Differential test of the x87 -> SSE2 translator (src/x87sse.c) against the
# original i386 code, on synthetic functions and on hw.dylib and client.dylib.
# First proves on damaged code that it notices mistakes. Until src/x87sse.c
# exists it compares the original with itself. X87SSE_ARGS: see the source.
HALF_LIFE = $(HOME)/Library/Application Support/Steam/steamapps/common/Half-Life
X87SSE_TEST = /private/tmp/mac32-test-x87sse
test-x87sse:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-x87sse.c $(wildcard src/x87sse.c) src/tramp.s -o $(X87SSE_TEST)
	codesign --force --sign - $(X87SSE_TEST)
	arch -x86_64 $(X87SSE_TEST) --faults "$(HALF_LIFE)"
	arch -x86_64 $(X87SSE_TEST) $(X87SSE_ARGS) "$(HALF_LIFE)"
.PHONY: test-x87sse

# The drawing functions patches/goldsrc_x87.c replaces, against their originals
# at the precision the game runs at: how far do the results drift?
X87_RENDER_INPUTS = 100000
X87_RENDER_TEST = /private/tmp/mac32-test-x87-render
test-x87-render:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-x87-render.c src/x87sse.c src/tramp.s -o $(X87_RENDER_TEST)
	codesign --force --sign - $(X87_RENDER_TEST)
	@fail=0; pids=; for part in 1 2 3 4 5 6; do arch -x86_64 $(X87_RENDER_TEST) "$(HALF_LIFE)" $(X87_RENDER_INPUTS) $$part/6 & pids="$$pids $$!"; done; \
	for pid in $$pids; do wait $$pid || fail=1; done; exit $$fail
.PHONY: test-x87-render

# patches/goldsrc_exact.c against the engine's own code: not one bit may differ.
EXACT_TEST = /private/tmp/mac32-test-goldsrc-exact
test-goldsrc-exact: src/fastlibc.h
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-exact.c src/x87sse.c src/tramp.s -o $(EXACT_TEST)
	codesign --force --sign - $(EXACT_TEST)
	arch -x86_64 $(EXACT_TEST) "$(HALF_LIFE)" $(EXACT_ARGS)
.PHONY: test-goldsrc-exact

# patches/goldsrc_light.c against the engine's own code at 53 bits and the copies it replaces: not one bit may differ.
LIGHT_TEST = /private/tmp/mac32-test-goldsrc-light
test-goldsrc-light: src/fastlibc.h
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-light.c src/x87sse.c src/tramp.s -o $(LIGHT_TEST)
	codesign --force --sign - $(LIGHT_TEST)
	arch -x86_64 $(LIGHT_TEST) "$(HALF_LIFE)" $(LIGHT_ARGS)
.PHONY: test-goldsrc-light

# patches/goldsrc_water.c against the engine's own loop: not one bit may differ at 53-bit precision.
WATER_TEST = /private/tmp/mac32-test-goldsrc-water
test-goldsrc-water: src/fastlibc.h
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-water.c src/x87sse.c src/tramp.s -o $(WATER_TEST)
	codesign --force --sign - $(WATER_TEST)
	arch -x86_64 $(WATER_TEST) "$(HALF_LIFE)" $(WATER_ARGS)
.PHONY: test-goldsrc-water

# patches/goldsrc_hulls.c and the exact copies it calls, on the game's models: not one bit may differ.
HULLS_TEST = /private/tmp/mac32-test-goldsrc-hulls
test-goldsrc-hulls:
	xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -Wno-unused-function -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-hulls.c src/x87sse.c src/tramp.s -o $(HULLS_TEST)
	codesign --force --sign - $(HULLS_TEST)
	arch -x86_64 $(HULLS_TEST) "$(HALF_LIFE)" $(HULLS_ARGS)
.PHONY: test-goldsrc-hulls

# patches/goldsrc_weapons.c against the client's own code: not one bit may differ.
WEAPONS_TEST = /private/tmp/mac32-test-goldsrc-weapons
test-goldsrc-weapons:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-weapons.c src/x87sse.c src/tramp.s -o $(WEAPONS_TEST)
	codesign --force --sign - $(WEAPONS_TEST)
	arch -x86_64 $(WEAPONS_TEST) "$(HALF_LIFE)" $(WEAPONS_ARGS)
.PHONY: test-goldsrc-weapons

# The translator's exact mode (src/x87exact.h) on random x87 programs: not one bit may differ.
X87_EXACT_TEST = /private/tmp/mac32-test-x87-exact
test-x87-exact:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-x87-exact.c src/x87sse.c src/tramp.s -o $(X87_EXACT_TEST)
	codesign --force --sign - $(X87_EXACT_TEST)
	arch -x86_64 $(X87_EXACT_TEST) $(X87_EXACT_ARGS)
.PHONY: test-x87-exact

# patches/goldsrc_copies.c against the code as shipped: not one bit may differ.
COPIES_TEST = /private/tmp/mac32-test-goldsrc-copies
test-goldsrc-copies:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-copies.c src/x87sse.c src/tramp.s -o $(COPIES_TEST)
	codesign --force --sign - $(COPIES_TEST)
	arch -x86_64 $(COPIES_TEST) "$(HALF_LIFE)" $(COPIES_ARGS)
.PHONY: test-goldsrc-copies

# patches/char_width.h against the engine's own lookup.
CHAR_WIDTH_TEST = /private/tmp/mac32-test-char-width
test-char-width:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-char-width.c src/x87sse.c src/tramp.s -o $(CHAR_WIDTH_TEST)
	codesign --force --sign - $(CHAR_WIDTH_TEST)
	arch -x86_64 $(CHAR_WIDTH_TEST) "$(HALF_LIFE)"
.PHONY: test-char-width

# patches/goldsrc_x87_exact.c against the libraries as shipped: not one bit may differ.
GOLDSRC_X87_EXACT_TEST = /private/tmp/mac32-test-goldsrc-x87-exact
test-goldsrc-x87-exact: src/fastlibc.h
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-goldsrc-x87-exact.c src/x87sse.c src/tramp.s -o $(GOLDSRC_X87_EXACT_TEST)
	codesign --force --sign - $(GOLDSRC_X87_EXACT_TEST)
	arch -x86_64 $(GOLDSRC_X87_EXACT_TEST) "$(HALF_LIFE)" $(GOLDSRC_X87_EXACT_ARGS)
.PHONY: test-goldsrc-x87-exact

# Every copy in both lists against its original, one function at a time on made-up memory.
# X87_ANY_ARGS: --seconds per function (1), --only a,b, -v.
X87_ANY_TEST = /private/tmp/mac32-test-x87-any
test-x87-any:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror -Wl,-pagezero_size,0x1000 \
	  tools/test-x87-any.c src/tramp.s -o $(X87_ANY_TEST)
	codesign --force --sign - $(X87_ANY_TEST)
	arch -x86_64 $(X87_ANY_TEST) "$(HALF_LIFE)" $(X87_ANY_ARGS)
.PHONY: test-x87-any

# An app bundle around the same binary, so the game window has an app identity
# (Dock, window tools). Launch through Mac32.app/Contents/MacOS/mac32.
APP = Mac32.app
VERSION ?= 0.1
app: mac32 guest
	mkdir -p $(APP)/Contents/MacOS/guest
	cp mac32 $(PRESENT) $(APP)/Contents/MacOS/
	cp guest/libmac32rt.dylib guest/libmac32cxx.dylib guest/libmac32cxx2.dylib guest/libmac32ios.dylib guest/selftest.dylib guest/extest.dylib $(APP)/Contents/MacOS/guest/
	mkdir -p $(APP)/Contents/Resources
	cp bin/mac32 $(APP)/Contents/Resources/mac32
	cp tools/half-life-2-shaders.cfg tools/portal-shaders.cfg $(APP)/Contents/Resources/
	printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' \
	  '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
	  '<plist version="1.0"><dict>' \
	  '<key>CFBundleIdentifier</key><string>com.khesin.mac32</string>' \
	  '<key>CFBundleName</key><string>mac32</string>' \
	  '<key>CFBundleExecutable</key><string>mac32</string>' \
	  '<key>CFBundlePackageType</key><string>APPL</string>' \
	  '<key>NSHighResolutionCapable</key><false/>' \
	  '<key>CFBundleDisplayName</key><string>mac32</string>' \
	  '<key>CFBundleShortVersionString</key><string>$(VERSION)</string>' \
	  '<key>CFBundleVersion</key><string>$(VERSION)</string>' \
	  '<key>CFBundleDocumentTypes</key><array><dict>' \
	  '<key>CFBundleTypeName</key><string>32-bit Mac app</string>' \
	  '<key>CFBundleTypeRole</key><string>Viewer</string>' \
	  '<key>LSHandlerRank</key><string>Alternate</string>' \
	  '<key>LSItemContentTypes</key><array><string>com.apple.application-bundle</string>' \
	  '<string>public.unix-executable</string></array></dict></array>' \
	  '</dict></plist>' > $(APP)/Contents/Info.plist
	@echo "codesign $(APP)"
	@said=$$(codesign -s - --force $(APP)/Contents/MacOS/guest/*.dylib 2>&1) || { echo "$$said" >&2; exit 1; }
	@said=$$(codesign -s - --force $(APP) 2>&1) || { echo "$$said" >&2; exit 1; }
.PHONY: app

# mac32 on your PATH: links bin/mac32 into $(PREFIX)/bin (the engine stays here)
PREFIX ?= $(HOME)/.local
install: app
	mkdir -p $(PREFIX)/bin
	ln -sf $(CURDIR)/bin/mac32 $(PREFIX)/bin/mac32
	@echo "installed $(PREFIX)/bin/mac32 (make sure $(PREFIX)/bin is on your PATH)"
.PHONY: install

# A release: Mac32.app with the license and README, zipped, plus its SHA-256.
#   make dist VERSION=0.2
DIST = dist/mac32-$(VERSION)
dist: app
	rm -rf $(DIST) $(DIST)-macos.zip
	mkdir -p $(DIST)
	ditto $(APP) $(DIST)/Mac32.app
	cp README.md COPYING NOTICE $(DIST)/
	codesign -s - --force --deep $(DIST)/Mac32.app
	cd dist && ditto -c -k --norsrc --noextattr --noqtn --keepParent mac32-$(VERSION) mac32-$(VERSION)-macos.zip
	cd dist && shasum -a 256 mac32-$(VERSION)-macos.zip > mac32-$(VERSION)-macos.zip.sha256
	@echo "built $(DIST)-macos.zip"
.PHONY: dist

# patches/bone_math.h against the same formulas written plainly: not one float may differ.
BONE_MATH_TEST = /private/tmp/mac32-test-bone-math
test-bone-math:
	xcrun clang -arch x86_64 -O2 $(WARN) -Werror tools/test-bone-math.c -o $(BONE_MATH_TEST)
	arch -x86_64 $(BONE_MATH_TEST)
.PHONY: test-bone-math

# patches/goldsrc_lambert.c: model parts drawn natively against plain OpenGL.
STUDIO_MESH_TEST = /private/tmp/mac32-test-studio-mesh
test-studio-mesh:
	xcrun clang -arch x86_64 -O1 $(WARN) -DGL_SILENCE_DEPRECATION \
	  -Wl,-dead_strip,-pagezero_size,0x1000 -framework OpenGL tools/test-studio-mesh.c -o $(STUDIO_MESH_TEST)
	codesign --force --sign - $(STUDIO_MESH_TEST)
	arch -x86_64 $(STUDIO_MESH_TEST)
.PHONY: test-studio-mesh
