# libmizu — the canonical (and only) build: static and shared libraries,
# the test tiers, bench, and install. Consumers integrate the vendored
# sources or the amalgamation (tools/amalgamate.sh) with their own build
# system. Windows builds via tools/build-win.bat (clang-cl).

CC      ?= cc
AR      ?= ar
PREFIX  ?= /usr/local
DESTDIR ?=

# The version is single-sourced in include/mizu.h (release.yml's tag gate
# keys on it); derive it so the soname, pkg-config and docs banner agree.
VERSION_MAJOR := $(shell awk '/define MIZU_VERSION_MAJOR / { print $$3 }' include/mizu.h)
VERSION_MINOR := $(shell awk '/define MIZU_VERSION_MINOR / { print $$3 }' include/mizu.h)
VERSION_PATCH := $(shell awk '/define MIZU_VERSION_PATCH / { print $$3 }' include/mizu.h)
VERSION := $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)

CPPFLAGS += -Iinclude -Isrc
CFLAGS   ?= -O2
# `override`: a CFLAGS given on the command line (the sanitizer and
# coverage builds) would otherwise discard every append below and build
# without the dialect, warning and visibility flags the library ships with.
override CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden
LDFLAGS  ?=

# GCC's -Wtsan flags every atomic_thread_fence as unsupported under
# -fsanitize=thread (its TSan does not instrument fences). The fences
# pair with seq_cst RMWs TSan does model, and the leg has always run
# clean with the warning non-fatal; -Werror would now fail the build, so
# the warning is silenced where the compiler knows the option (clang
# rejects it, so it is probed rather than assumed).
ifneq (,$(findstring -fsanitize=thread,$(CFLAGS)))
  override CFLAGS += $(shell echo | $(CC) -Wno-tsan -Werror -x c -c - -o /dev/null 2>/dev/null && echo -Wno-tsan)
endif

UNAME := $(shell uname -s)

# Controlled Linux builds supply the feature macro before every system
# header; the amalgamation keeps its own self-contained source prologue.
FEATURE_CPPFLAGS :=
ifeq ($(UNAME),Linux)
  FEATURE_CPPFLAGS := -D_GNU_SOURCE
  override CPPFLAGS += $(FEATURE_CPPFLAGS)
endif

# Every TU is platform-guarded internally, so all sources compile
# everywhere (a foreign platform's file is empty).
SRC := $(wildcard src/*.c)
OBJ := $(SRC:.c=.o)
TEST_OBJ := $(patsubst src/%.c,build/test/%.o,$(SRC))
TEST_CPPFLAGS := -DMIZU_DEBUG -DMIZU_TEST_HOOKS
TEST_UNIT_CPPFLAGS = $(TEST_CPPFLAGS) -DMIZU_TEST_CORPUS_DIR=\"$(abspath tests/interop)\"
LINK_TEST = $(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS)

STATIC := libmizu.a
TEST_STATIC := build/test/libmizu_test.a

# MIZU_API defaults to empty (static linkage — vendored, amalgamated,
# MinGW — needs no macro); the object sets feeding the shared library
# define MIZU_SHARED for the visibility attribute.
ifeq ($(UNAME),Darwin)
  override CFLAGS += -fPIC
  override CPPFLAGS += -DMIZU_SHARED
  SHARED  := libmizu.$(VERSION_MAJOR).dylib
  # the install name bakes PREFIX at link time: the .prefix stamp below
  # relinks the dylib when PREFIX changes, so `make install PREFIX=...`
  # never ships an id pointing at the build-time prefix
  SONAME_FLAG := -Wl,-install_name,$(PREFIX)/lib/libmizu.$(VERSION_MAJOR).dylib
  SHARED_LD := -dynamiclib $(SONAME_FLAG)
  SYMLINKS := libmizu.dylib
  PC_LIBS_PRIVATE :=
else ifneq (,$(filter MINGW% UCRT% CLANG%,$(UNAME)))
  # MSYS2/MinGW (the R package's Rtools toolchain): static lib + test
  # tiers only — the Windows DLL is tools/build-win.bat's job (clang-cl).
  SHARED  :=
  SYMLINKS :=
  PC_LIBS_PRIVATE :=
else
  # -fPIC: the one object set serves both libs; x86_64 ld refuses
  # non-PIC (TLS slot in err_tls.c) in the shared link. Not MinGW: PE is
  # always PIC and gcc warns on the flag.
  override CFLAGS += -fPIC
  override CPPFLAGS += -DMIZU_SHARED
  SHARED  := libmizu.so.$(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)
  SONAME_FLAG := -Wl,-soname,libmizu.so.$(VERSION_MAJOR)
  SHARED_LD := -shared $(SONAME_FLAG)
  SYMLINKS := libmizu.so.$(VERSION_MAJOR) libmizu.so
  # -lrt: shm_open lives in librt on glibc < 2.34 (RHEL 8, Ubuntu 20.04);
  # an empty stub on later glibc and on musl, so always safe to name
  LDLIBS += -pthread -lrt
  PC_LIBS_PRIVATE := -pthread -lrt
endif

TEST_UNIT_SRC := $(wildcard tests/unit/*.c)
TEST_UNIT_BIN := $(TEST_UNIT_SRC:.c=)
TEST_INT_SRC  := $(wildcard tests/integration/*.c)
TEST_INT_BIN  := $(TEST_INT_SRC:.c=)
TEST_SOAK_SRC := $(wildcard tests/soak/*.c)
TEST_SOAK_BIN := $(TEST_SOAK_SRC:.c=)
BENCH_SRC     := $(wildcard bench/*.c)
BENCH_BIN     := $(BENCH_SRC:.c=)

# The fuzz tier builds with clang's libFuzzer + ASan + UBSan and runs as
# short fixed-seed bursts (deterministic given seed and run count).
FUZZ_SRC  := $(wildcard tests/fuzz/*.c)
FUZZ_BIN  := $(FUZZ_SRC:.c=)
FUZZ_OBJ  := $(patsubst src/%.c,build/fuzz/%.o,$(SRC))
FUZZ_STATIC := build/fuzz/libmizu_fuzz.a
FUZZ_CC   ?= clang
FUZZ_SAN  ?= -fsanitize=fuzzer,address,undefined
FUZZ_RUNS ?= 100000
FUZZ_SEED ?= 1
FUZZ_MAX_LEN ?= 4096
FUZZ_CPPFLAGS = -Iinclude -Isrc $(FEATURE_CPPFLAGS) $(TEST_CPPFLAGS)
FUZZ_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Werror \
              -g -O1 $(FUZZ_SAN) -fno-omit-frame-pointer

.PHONY: all static shared test test-unit test-tools test-ext test-abi \
        test-abi-policy check-abi-release abi-manifest test-integration test-soak \
        test-fuzz test-amalgamation check-release bench check-bench-sources \
        coverage coverage-run \
        coverage-export install uninstall clean amalgamation tidy docs

all: static shared

static: $(STATIC)

shared: $(SHARED)

# The PREFIX stamp: rewritten only when PREFIX changes, so the shared
# library (whose macOS install name embeds it) relinks exactly then.
.prefix: FORCE
	@echo '$(PREFIX)' | cmp -s - $@ || echo '$(PREFIX)' > $@

FORCE:
.PHONY: FORCE

$(STATIC): $(OBJ)
	$(AR) rcs $@ $(OBJ)

ifneq ($(SHARED),)
$(SHARED): $(OBJ) .prefix
	$(CC) $(SHARED_LD) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)
endif

src/%.o: src/%.c include/mizu.h include/mizu_ext.h src/internal.h src/mizu_attr.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(TEST_STATIC): $(TEST_OBJ)
	$(AR) rcs $@ $(TEST_OBJ)

build/test/%.o: src/%.c include/mizu.h include/mizu_ext.h src/internal.h src/mizu_attr.h
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(TEST_CPPFLAGS) $(CFLAGS) -c -o $@ $<

# Test tiers link a separate debug + test-hook archive, so release objects
# and benchmarks never share flag-contaminated objects with test builds.
# Unit (in-process, per-PR), integration (real fork/spawn
# children), soak (minutes-long contention runs; on demand). Integration
# tests compile against the installed headers (mizu.h + mizu_ext.h) only
# (-Isrc filtered out) — the API's compile-time contract check; unit
# tests may include internal.h. Every tier carries CFLAGS and LDFLAGS,
# so the sanitizer and coverage builds link the instrumented test archive.
tests/unit/%: tests/unit/%.c $(TEST_STATIC)
	$(LINK_TEST) $(TEST_UNIT_CPPFLAGS) -o $@ $< $(TEST_STATIC) $(LDLIBS)

# The standalone region-layer consumer must not acquire transport dependencies.
tests/unit/test_region_layer: tests/unit/test_region_layer.c src/shm.c src/err_tls.c src/err.c
	$(LINK_TEST) $(TEST_CPPFLAGS) -o $@ $< src/shm.c src/err_tls.c src/err.c $(LDLIBS)

tests/unit/test_arrow tests/unit/test_layout: tests/unit/test_fixture.h
tests/unit/test_channel tests/unit/test_notify: tests/unit/test_util.h

tests/integration/%: tests/integration/%.c $(TEST_STATIC)
	$(filter-out -Isrc,$(LINK_TEST)) $(TEST_CPPFLAGS) \
	  -o $@ $< $(TEST_STATIC) $(LDLIBS)

# The ext-tier contract proof: references every mizu_ext.h symbol with
# internal.h absent from the include path (-Isrc filtered out), probing
# the exported dual-form symbols (EXT_PROBE_EXPORTS) against the static
# lib.
tests/ext_surface: tests/ext_surface.c $(TEST_STATIC)
	$(filter-out -Isrc,$(LINK_TEST)) $(TEST_CPPFLAGS) \
	  -DEXT_PROBE_EXPORTS -o $@ $< $(TEST_STATIC) $(LDLIBS)

test-ext: tests/ext_surface
	@./tests/ext_surface

ABI_DEBUG_PROBE := build/abi/probe-debug
ABI_RELEASE_PROBE := build/abi/probe-release
ABI_DEBUG_MANIFEST := build/abi/manifest-debug.txt
ABI_RELEASE_MANIFEST := build/abi/manifest-release.txt

$(ABI_DEBUG_PROBE): tests/abi_manifest.c include/mizu.h include/mizu_ext.h Makefile
	@mkdir -p $(@D)
	$(LINK_TEST) $(TEST_CPPFLAGS) -o $@ $< $(LDLIBS)

$(ABI_RELEASE_PROBE): tests/abi_manifest.c include/mizu.h include/mizu_ext.h Makefile
	@mkdir -p $(@D)
	$(LINK_TEST) -o $@ $< $(LDLIBS)

$(ABI_DEBUG_MANIFEST): $(ABI_DEBUG_PROBE)
	./$< > $@

$(ABI_RELEASE_MANIFEST): $(ABI_RELEASE_PROBE)
	./$< > $@

test-abi: $(ABI_DEBUG_MANIFEST) $(ABI_RELEASE_MANIFEST)
	./$(ABI_DEBUG_PROBE) --compare $(ABI_DEBUG_MANIFEST) $(ABI_RELEASE_MANIFEST)

test-abi-policy: $(ABI_RELEASE_MANIFEST)
	python3 tools/abi_manifest.py check --baseline abi/baseline.manifest \
	  --current $(ABI_RELEASE_MANIFEST) --records abi/compatibility.json

abi-manifest: $(ABI_RELEASE_PROBE)
	python3 tools/abi_manifest.py generate --probe $(ABI_RELEASE_PROBE) \
	  --output build/abi/current.manifest

check-abi-release: test-abi
	python3 tools/abi_manifest.py check --baseline abi/baseline.manifest \
	  --current $(ABI_RELEASE_MANIFEST) --records abi/compatibility.json \
	  --require-release "$(RELEASE)" --require-no-records

test: test-unit test-ext test-abi

test-tools: test-abi-policy check-bench-sources
	python3 tools/test_bench.py
	python3 tools/bench.py lint
	python3 tools/test_interop_corpus.py
	python3 tools/test_abi_manifest.py
	python3 tools/test_check_agents_md.py
	python3 tools/check_agents_md.py
	tools/check-rmw.sh
	tools/test_check_rmw.sh
	tools/test_check_release.sh

test-unit: $(TEST_UNIT_BIN)
	@for t in $(TEST_UNIT_BIN); do echo "== $$t"; ./$$t || exit 1; done

test-integration: $(TEST_INT_BIN)
	@for t in $(TEST_INT_BIN); do echo "== $$t"; ./$$t || exit 1; done

# Duration in seconds per binary; MIZU_SOAK_SECONDS overrides.
SOAK_SECONDS ?= 120

tests/soak/%: tests/soak/%.c $(TEST_STATIC)
	$(LINK_TEST) $(TEST_CPPFLAGS) -o $@ $< $(TEST_STATIC) $(LDLIBS)

test-soak: $(TEST_SOAK_BIN)
	@for t in $(TEST_SOAK_BIN); do \
	  echo "== $$t"; \
	  MIZU_SOAK_SECONDS=$${MIZU_SOAK_SECONDS:-$(SOAK_SECONDS)} ./$$t || exit 1; \
	done

# Fuzz: libFuzzer harnesses for the parsers a crashed peer can leave
# torn. A dedicated archive retains the sanitizer and coverage
# instrumentation while sharing the core compilation across harnesses.
build/fuzz/%.o: src/%.c include/mizu.h include/mizu_ext.h src/internal.h src/mizu_attr.h
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_CPPFLAGS) $(FUZZ_CFLAGS) -c -o $@ $<

$(FUZZ_STATIC): $(FUZZ_OBJ)
	$(AR) rcs $@ $(FUZZ_OBJ)

tests/fuzz/%: tests/fuzz/%.c $(FUZZ_STATIC)
	$(FUZZ_CC) $(FUZZ_CPPFLAGS) $(FUZZ_CFLAGS) -DFUZZ_MAX_LEN=$(FUZZ_MAX_LEN) \
	  -o $@ $< $(FUZZ_STATIC) $(LDLIBS)

test-fuzz: $(FUZZ_BIN)
	@for f in $(FUZZ_BIN); do \
	  echo "== $$f"; \
	  ./$$f -runs=$(FUZZ_RUNS) -seed=$(FUZZ_SEED) -max_len=$(FUZZ_MAX_LEN) || exit 1; \
	done

# Bench: report-only microbenchmarks (no timing asserts — runner
# variance). A regression verdict comes only from `tools/bench.py ab`,
# and the per-release measurements in bench/notes.md are written by
# `tools/bench.py record` (dev/design/tooling.md).
bench/%: bench/%.c $(STATIC)
	$(LINK_TEST) -Ibench -o $@ $< $(STATIC) $(LDLIBS)

BENCH_REGISTERED := $(shell grep -l '^\#include "bench\.h"' $(BENCH_SRC) /dev/null)
$(BENCH_REGISTERED:.c=): bench/bench.h

bench: $(BENCH_BIN)
	@for b in $(BENCH_BIN); do echo "== $$b"; ./$$b || exit 1; done

# A registered bench source (one that includes bench.h) is compiled
# against each release the driver measures: the public headers only.
check-bench-sources:
	@bad=$$(grep -l '^#include "internal\.h"' $(BENCH_REGISTERED) /dev/null); \
	if [ -n "$$bad" ]; then \
	  echo "registered bench source includes internal.h: $$bad" >&2; exit 1; \
	fi

# Coverage: llvm-cov over the unit tier, report-only (line-coverage
# targets mislead on lock-free paths). Needs clang + the LLVM tools
# (via xcrun on macOS).
ifeq ($(UNAME),Darwin)
  LLVM_PROFDATA ?= xcrun llvm-profdata
  LLVM_COV      ?= xcrun llvm-cov
else
  LLVM_PROFDATA ?= llvm-profdata
  LLVM_COV      ?= llvm-cov
endif

# The instrumented unit-tier run, shared by the report and export
# targets (each follows with its own llvm-cov step).
COV_OBJECTS := $(firstword $(TEST_UNIT_BIN)) \
  $(addprefix -object ,$(filter-out $(firstword $(TEST_UNIT_BIN)),$(TEST_UNIT_BIN)))

coverage-run:
	$(MAKE) clean
	LLVM_PROFILE_FILE="mizu-%p.profraw" $(MAKE) CC=clang \
	  CFLAGS="-O1 -g -fprofile-instr-generate -fcoverage-mapping" \
	  LDFLAGS="-fprofile-instr-generate" test-unit
	$(LLVM_PROFDATA) merge -sparse mizu-*.profraw -o mizu.profdata

coverage: coverage-run
	$(LLVM_COV) report $(COV_OBJECTS) -instr-profile=mizu.profdata
	rm -f mizu-*.profraw mizu.profdata
	$(MAKE) clean   # leave no instrumented objects behind

# The Codecov upload file (CI's coverage job): the lcov export — the
# one llvm-cov format Codecov parses natively (the JSON export errors
# server-side), minus the branch records: Codecov counts a
# partial-branch line as uncovered, and the project's metric is line
# coverage. coverage.lcov is gitignored.
coverage-export: coverage-run
	$(LLVM_COV) export -format=lcov $(COV_OBJECTS) \
	  -instr-profile=mizu.profdata | grep -v -E '^(BRDA|BRF|BRH)' > coverage.lcov
	rm -f mizu-*.profraw mizu.profdata
	$(MAKE) clean   # leave no instrumented objects behind

# The amalgamation smoke test: generate mizu.c + mizu.h. CI compiles the
# unit tests against mizu.c, then links and runs a public-only program
# against the pair with no defines — the consumer contract, and the
# proof that mizu.h is self-contained (the unit test includes
# internal.h, so it cannot serve as that proof).
amalgamation:
	tools/amalgamate.sh

# Unit coverage over the amalgamation shares one debug + hook object. The
# stale-mixture script builds the no-defines object once for all three public
# consumer forms, whose source prologue must supply its own Linux features.
test-amalgamation:
	tools/amalgamate.sh
	@mkdir -p build/amalgamation
	$(CC) -I. -Isrc $(FEATURE_CPPFLAGS) $(TEST_CPPFLAGS) $(CFLAGS) \
	  $(LDFLAGS) -c mizu.c -o build/amalgamation/mizu_test.o
	@for t in $(filter-out tests/unit/test_go_live.c,$(TEST_UNIT_SRC)); do \
	  b=build/amalgamation/$$(basename $$t .c); \
	  echo "== $$t (amalgamation)"; \
	  $(LINK_TEST) -I. -Isrc $(FEATURE_CPPFLAGS) $(TEST_UNIT_CPPFLAGS) \
	    -o $$b $$t build/amalgamation/mizu_test.o $(LDLIBS) || exit 1; \
	  ./$$b || exit 1; \
	done
	tools/test_amalgamation_stale.sh

build/release/%: tests/unit/%.c $(STATIC)
	@mkdir -p $(@D)
	$(LINK_TEST) -o $@ $< $(STATIC) $(LDLIBS)

build/release/test_arrow: tests/unit/test_fixture.h

check-release: test-abi test-abi-policy build/release/test_assert \
               build/release/test_wire build/release/test_spill \
               build/release/test_stage_bytes build/release/test_arrow
	./build/release/test_assert
	./build/release/test_wire
	./build/release/test_spill
	./build/release/test_stage_bytes
	./build/release/test_arrow
	tools/check-release.sh $(STATIC)

# API reference: Doxygen over the two installed headers (the Doxyfile adds
# the markdown pages). MIZU_VERSION feeds the Doxyfile's PROJECT_NUMBER.
# Output in docs/html (gitignored); the docs workflow publishes gh-pages.
docs:
	MIZU_VERSION=$(VERSION) doxygen Doxyfile

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib \
	         $(DESTDIR)$(PREFIX)/lib/pkgconfig
	cp include/mizu.h include/mizu_ext.h $(DESTDIR)$(PREFIX)/include/
	cp $(STATIC) $(DESTDIR)$(PREFIX)/lib/$(STATIC)
	sed -e 's|@PREFIX@|$(PREFIX)|g' \
	    -e 's|@VERSION@|$(VERSION)|g' \
	    -e 's|@LIBS_PRIVATE@|$(PC_LIBS_PRIVATE)|g' \
	    libmizu.pc.in > $(DESTDIR)$(PREFIX)/lib/pkgconfig/libmizu.pc
ifneq ($(SHARED),)
	cp $(SHARED) $(DESTDIR)$(PREFIX)/lib/$(SHARED)
	@for l in $(SYMLINKS); do \
	  ln -sf $(SHARED) $(DESTDIR)$(PREFIX)/lib/$$l; \
	done
endif

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/include/mizu.h \
	      $(DESTDIR)$(PREFIX)/include/mizu_ext.h
	rm -f $(DESTDIR)$(PREFIX)/lib/pkgconfig/libmizu.pc
	rm -f $(DESTDIR)$(PREFIX)/lib/$(STATIC)
ifneq ($(SHARED),)
	rm -f $(DESTDIR)$(PREFIX)/lib/$(SHARED) $(SYMLINKS:%=$(DESTDIR)$(PREFIX)/lib/%)
endif

# Compilation database for clangd (which then picks up .clang-tidy and
# .clang-format automatically). Regenerate after flag changes.
compile_commands.json: Makefile
	@rm -f $@.tmp
	@echo '[' >> $@.tmp
	@for s in $(SRC); do \
	  printf '  {"directory": "%s", "file": "%s", "command": "%s"},\n' \
	    "$(CURDIR)" "$$s" \
	    "$(CC) $(CPPFLAGS) $(CFLAGS) -c $$s -o $${s%.c}.o" >> $@.tmp; \
	done
	@sed -i.bak '$$ s/,$$//' $@.tmp && rm -f $@.tmp.bak
	@echo ']' >> $@.tmp
	@mv $@.tmp $@

# clang-tidy over the library sources (config in .clang-tidy). Report-only.
# TIDY overrides the binary (e.g. TIDY=/opt/homebrew/opt/llvm/bin/clang-tidy).
TIDY ?= clang-tidy
tidy:
	$(TIDY) $(SRC) -- $(CPPFLAGS) $(CFLAGS)

clean:
	rm -f $(OBJ) $(STATIC) $(SHARED) $(TEST_UNIT_BIN) $(TEST_INT_BIN) \
	      $(TEST_SOAK_BIN) $(FUZZ_BIN) $(BENCH_BIN) tests/ext_surface .prefix
	rm -rf mizu.c mizu.h mizu_ext.h mizu_ext.c mizu-*.profraw mizu.profdata \
	      compile_commands.json docs/html docs/xml coverage.lcov build dist \
	      $(addsuffix .dSYM,$(TEST_UNIT_BIN) $(TEST_INT_BIN) $(TEST_SOAK_BIN) \
	                         $(FUZZ_BIN) $(BENCH_BIN) tests/ext_surface)
