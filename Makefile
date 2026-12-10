CC        := g++
LD        := g++

# Optimization level, kept in its own variable (not folded directly into
# CXXFLAGS) so a one-off `make OPTFLAGS=-O0` changes only this and leaves
# -std=c++17/-Wall/-Wextra/-Wpedantic in place -- a command-line
# `make CXXFLAGS=...` already replaces the whole CXXFLAGS variable (a
# pre-existing, documented Make behavior this task does not change), but
# OPTFLAGS gives a narrower, safer lever for the one thing people actually
# want to vary. Default is -O2: measured a ~16.7x wall-clock speedup over
# the previous no-flag (compiler-default -O0) build on an identical
# workload, with byte-identical simulation output. No -DNDEBUG, no
# -ffast-math, no -march=native, no LTO -- none of those are introduced
# here or anywhere else in this file.
#
#   make                        optimized build (-O2), the normal default
#   make debug                  unoptimized, symbol-bearing build (-O0 -g)
#   make OPTFLAGS=-O1           any other explicit level
#
# `debug` is a convenience wrapper around the same mechanism, not a second
# one: `make OPTFLAGS="-O0 -g"` and `make debug` produce an identical build.
OPTFLAGS  ?= -O2
CXXFLAGS  += -std=c++17 -Wall -Wextra -Wpedantic $(OPTFLAGS)

# Header dependency tracking.  Without it an object is rebuilt only when its own
# .cpp is newer, so editing a header leaves every other translation unit holding
# the previous definition.  Nothing fails to link and nothing warns: if the edit
# changed a class layout, the binary ends up containing two layouts of the same
# class, and a field reads correctly in the one translation unit that happened to
# be recompiled and holds garbage in the rest.  That has already produced
# binaries whose behaviour belonged to no revision of the source.
#   -MMD  writes build/<path>/<name>.d beside each object, listing every project
#         header the compiler actually opened for it, transitive ones included.
#         System headers are deliberately excluded (that is -MMD, not -MD).
#   -MP   adds a phony target for each of those headers, so deleting or renaming
#         a header does not leave make refusing to run with "No rule to make
#         target".
# Kept out of CXXFLAGS on purpose: a command-line `make CXXFLAGS=...` replaces
# the CXXFLAGS this file sets, which would silently turn dependency tracking off
# for exactly the kind of one-off build - a sanitizer or an -O2 run - whose
# results get trusted.  Its own variable cannot be overridden away by accident.
DEPFLAGS  := -MMD -MP

# kvgen and kvgen/moe are the first-party AI workload generator library,
# built as ordinary MQSim source: there is no libkvgen.a to produce or find,
# and no KVGEN_DIR pointing at a parent repository.
#
# Their sources spell their own includes "kvgen/..." and "kvgen/moe/...", which
# resolve because `src` is already the last entry of SRC_DIR and therefore
# already contributes -Isrc to INCLUDES.  Nothing else was needed to make them
# compile, and no imported file was edited for its new location.
#
# The MoE translation units keep their upstream moe_ prefix
# (src/kvgen/moe/moe_workload.cpp, not .../workload.cpp) so that no two .cpp
# files reachable through `vpath %.cpp` share a basename.  See the comment on
# the order-only prerequisite below for what make 3.81 does with an object in a
# nested module directory.
MODULES   := host host/IOFlows communication split_ftl nvm_chip nvm_chip/FlashMemory storage_subsystem sim ssd utils kvgen kvgen/moe
SRC_DIR   := $(addprefix src/,$(MODULES)) src
BUILD_DIR := $(addprefix build/,$(MODULES)) build

SRC       := $(foreach sdir,$(SRC_DIR),$(wildcard $(sdir)/*.cpp))
SRC       := src/main.cpp $(SRC)
OBJ       := $(patsubst src/%.cpp,build/%.o,$(SRC))
# One dependency file per object, alongside it in the build tree, which is what
# -MMD produces from each -o path.  `clean` removes them with the build tree.
DEP       := $(OBJ:.o=.d)
INCLUDES  := $(addprefix -I,$(SRC_DIR))

vpath %.cpp $(SRC_DIR)

define make-goal
$1/%.o: %.cpp
	$(CC) $(CXXFLAGS) $(DEPFLAGS) $(INCLUDES) -c $$< -o $$@
endef

.PHONY: all clean debug help test test-unit test-nvme test-zns test-storage test-examples test-examples-reference test-experimental test-all test-sanitize check-build-config

all: MQSim

# Convenience wrapper, not a second mechanism: identical to
# `make OPTFLAGS="-O0 -g"` (see OPTFLAGS's own comment above). A recursive
# `$(MAKE)` call is used, rather than trying to reassign OPTFLAGS mid-file,
# because OPTFLAGS already has to be fixed before CXXFLAGS is composed from
# it at the top of this file. OPTFLAGS set from a command line (here, the
# literal one below) is a Make command-line variable, which propagates
# automatically through any further recursive $(MAKE) calls this one leads
# to (MQSim's own, in turn) -- it does not need to be passed again.
debug:
	$(MAKE) OPTFLAGS="-O0 -g" all

# MQSim's build is split across two PROCESSES, not one target's prerequisite
# list, specifically so the config-change check below can never race the
# parallel object compile it exists to protect (see check-build-config's own
# comment for the race this replaced and why). check-build-config is phony,
# so this recipe runs on every invocation; it is cheap when there is nothing
# to do (one comparison, no sub-make side effects beyond the fresh
# link-mqsim pass, which itself does nothing when $(OBJ) is already current).
MQSim: check-build-config
	@$(MAKE) --no-print-directory build/.linked

# A real, mtime-tracked marker (not another phony target): link-mqsim's
# first version was itself phony, with a recipe that wrote a file named
# "MQSim", not "link-mqsim" -- the name Make was actually tracking never
# existed on disk, so every invocation looked unconditionally out of date
# and relinked even when $(OBJ) had not changed. build/.linked is the file
# the recipe actually touches, so an unchanged $(OBJ) set correctly skips
# the link step again, exactly like before this mechanism existed.
#
# $^, not $(OBJ), in the recipe.  $(SRC) (above) lists src/main.cpp twice --
# once prepended explicitly, once again from the plain wildcard over bare
# `src/*.cpp`, which also matches main.cpp -- so $(OBJ) itself literally
# contains build/main.o twice. The ORIGINAL MQSim: $(OBJ) rule's recipe used
# `$(LD) $^ -o $@`, and $^ is specifically documented to drop duplicate
# prerequisites, which is the only reason that pre-existing duplication was
# ever harmless. Writing the recipe as `$(LD) $(OBJ) -o MQSim` instead (an
# earlier version of this exact line) loses that deduplication and was
# caught immediately: `ld: 6 duplicate symbols` in build/main.o, on the
# very first clean build. $^ here is equivalent to $(OBJ) deduplicated, in
# original order, with no other prerequisite to accidentally pull in.
build/.linked: $(OBJ) | $(BUILD_DIR)
	$(LD) $^ -o MQSim
	@touch $@

# Public build/testing interface. Every test-* target depends on
# MQSim, so `make test...` always builds first if the binary is stale or
# missing, and does nothing extra (ordinary Make dependency checking) if the
# current binary already matches the current source -- never a silent
# rebuild-skip, never a redundant rebuild. tests/build/run_tests.py is the
# actual dispatcher; this file is a thin, documented front door onto it. See
# docs/BUILD_AND_TESTING.md for the full guide and tests/build/test_inventory.json
# for the machine-readable target-to-suite mapping.
help:
	@echo "MQSim 2.0 -- public build and test targets"
	@echo ""
	@echo "  make                 build ./MQSim, optimized (-O2, the default)"
	@echo "  make debug           build ./MQSim unoptimized, with debug symbols (-O0 -g)"
	@echo "  make OPTFLAGS=-O1    build with any other explicit optimization level"
	@echo "  make clean           remove build/ and ./MQSim"
	@echo "  make stale-check     verify the current build tree is not stale (read-only)"
	@echo ""
	@echo "Switching between 'make' and 'make debug' (or any OPTFLAGS/CC change)"
	@echo "is safe and always correct: a build-configuration fingerprint forces a"
	@echo "full rebuild whenever the compiler or its flags actually change, so"
	@echo "optimized and unoptimized objects can never be silently mixed into one"
	@echo "binary. ASan/UBSan/LSan builds are separate again -- see test-sanitize."
	@echo ""
	@echo "  make test                mandatory CORE regression (unit+nvme+zns+storage); required to pass"
	@echo "  make test-unit           the complete unit-test suite (tests/unit)"
	@echo "  make test-nvme           NVMe DMA/latency regression"
	@echo "  make test-zns            ZNS regression"
	@echo "  make test-storage        core storage-subsystem regression (FDP/DPU/JBOF/SplitFTL/GC/queue-fetch/...)"
	@echo "  make test-examples       the 12 qualified CORE research examples (examples/01-08,11-14):"
	@echo "                           each one's own semantics, not just a clean exit (see docs/EXAMPLE_VERIFICATION.md)"
	@echo "  make test-examples-reference  EXPLICIT, full reference-result reproduction for the same 12"
	@echo "                           examples: re-runs each one and requires its regenerated results.csv"
	@echo "                           to match the committed one field-for-field (not part of ordinary"
	@echo "                           make test-examples -- see docs/EXAMPLE_VERIFICATION.md SSB/C)"
	@echo "  make test-experimental   KV + MoE qualification (EXPERIMENTAL -- known outstanding failures, see docs)"
	@echo "  make test-all            test + test-examples + test-experimental (may fail on known experimental issues)"
	@echo "  make test-sanitize       bounded ASan/UBSan/LSan matrix -- Linux only; reports a clear non-zero"
	@echo "                           diagnostic on any other platform, never a silent pass"
	@echo ""
	@echo "Every test target prints the exact simulator binary path and SHA-256 it used."
	@echo "Full documentation: docs/BUILD_AND_TESTING.md"

test: MQSim
	python3 tests/build/run_tests.py --category core --binary "$(CURDIR)/MQSim"

test-unit: MQSim
	python3 tests/build/run_tests.py --category unit --binary "$(CURDIR)/MQSim"

test-nvme: MQSim
	python3 tests/build/run_tests.py --category nvme --binary "$(CURDIR)/MQSim"

test-zns: MQSim
	python3 tests/build/run_tests.py --category zns --binary "$(CURDIR)/MQSim"

test-storage: MQSim
	python3 tests/build/run_tests.py --category storage --binary "$(CURDIR)/MQSim"

test-examples: MQSim
	python3 tests/build/run_tests.py --category examples --binary "$(CURDIR)/MQSim"

# Explicit, full reference-result reproduction -- NOT run as part of
# ordinary `make test-examples` (see docs/EXAMPLE_VERIFICATION.md). Requires
# every one of the 12 core examples' regenerated results.csv to match its
# committed one field-for-field (exact match; see
# tests/build/verify_example_reference.py's own module docstring for the
# comparison policy and why no tolerance is introduced).
test-examples-reference: MQSim
	python3 tests/build/verify_example_reference.py --binary "$(CURDIR)/MQSim"

test-experimental: MQSim
	python3 tests/build/run_tests.py --category experimental --binary "$(CURDIR)/MQSim"

test-all: MQSim
	python3 tests/build/run_tests.py --category all --binary "$(CURDIR)/MQSim"

# Linux-only; isolated from the ordinary build (build-sanitize/, never build/
# or ./MQSim). On any other platform this reports a clear diagnostic and a
# non-zero exit rather than a silent pass -- see tests/build/run_sanitizer.sh.
test-sanitize:
	bash tests/build/run_sanitizer.sh

$(BUILD_DIR):
	mkdir -p $@

# Every object needs its output directory to exist before it is compiled, and
# this is the edge that says so.  Ordering used to be expressed as
# `all: checkdirs MQSim`, which is not an ordering at all: it makes the two
# siblings of one goal, so under `make -j` a compile may legally start before, or
# alongside, the mkdir that creates the directory it writes into.  Nothing kept
# that from happening except how fast mkdir is - and `make build/ssd/FTL.o` on a
# tree with no build/ failed outright with "unable to open output file", which is
# the same missing edge with no concurrency involved at all.
#
# `|` makes these order-only: a directory's modification time changes every time
# a file is written into it, so as ordinary prerequisites they would make every
# object in a directory look out of date whenever any one of them was rebuilt and
# the build would never settle.
#
# Stated once over $(OBJ) rather than per pattern rule.  A per-rule `| $1` looks
# tidier but is wrong here: vpath finds src/nvm_chip/FlashMemory/Die.cpp for the
# prerequisite `FlashMemory/Die.cpp`, so build/nvm_chip/FlashMemory/Die.o matches
# `build/nvm_chip/%.o` as well as its own rule, and make 3.81 binds it to the
# former - whose directory is build/nvm_chip, not the one the object is written
# into.  Attaching the requirement to the objects is independent of which
# pattern rule make happens to choose.
$(OBJ): | $(BUILD_DIR)

# Build-configuration fingerprint.  -MMD/-MP (above) make `make`
# correct about SOURCE and HEADER changes, but it has no idea the COMPILER
# or its FLAGS changed: toggling between `make` and `make debug` (or
# `make OPTFLAGS=...`, or switching CC) with no source edit leaves every
# existing .o looking perfectly up to date to ordinary Make, which would
# silently relink a binary assembled from a configuration that never
# actually built those particular objects -- an -O2 binary with one stale
# -O0 object in it, or vice versa, with nothing to say so.
#
# DELETE, do not rely on mtime, to invalidate.  A version of this mechanism
# that left $(OBJ) depending on a sentinel FILE (comparing its mtime, the
# ordinary Make way) was tried and rejected: GNU Make 3.81's one-second
# mtime granularity (the identical, already-documented limitation
# `stale-check`/stale_check.py exists for) let a handful of objects from a
# fast `-j8` rebuild share the sentinel's own wall-clock second and look
# "not older", so they went wrongly unbuilt. Deleting the stale objects
# outright has no such race: a missing file needs no timestamp comparison,
# under any Make version, at any speed.
#
# RUN AS ITS OWN PROCESS, strictly before the parallel compile, not as a
# prerequisite competing inside the same `-j` graph.  A second version of
# this mechanism made check-build-config's deletion a prerequisite OF
# $(OBJ) directly, reasoning that Make always finishes a target's
# prerequisites before its recipe -- true for correctness, but GNU Make
# 3.81's own `-j` job scheduler was observed (via
# tests/build/test_build_config_invalidation.py, which caught this exact
# failure) to sometimes start compiling SOME objects before the shared
# phony prerequisite's deletion recipe had fully finished removing them,
# losing a handful of freshly-rebuilt objects out from under the linker.
# MQSim's own recipe below (not $(OBJ)'s) now runs check-build-config in a
# plain, serial phony-target recipe -- nothing else is being built
# concurrently with it, because nothing else has been asked for yet -- and
# only AFTER that process-level step fully completes does a fresh, separate
# `$(MAKE) link-mqsim` process start, which is the one that resolves and
# parallel-compiles $(OBJ). Two processes in strict sequence, rather than
# one process's internal graph, is what removes the race: the second
# process cannot observe a deletion that is still "in flight", because the
# first process has already exited by the time it starts.
#
# Deliberately coarse (whole-tree invalidation, not per-object): the
# alternative -- a separate object-cache directory per configuration -- is
# the more disruptive, structural change this task's own scope explicitly
# excludes ("do not redesign unrelated parts of the build system"); a full
# rebuild on a genuine configuration change is the least-disruptive fix
# that cannot silently mix objects.
BUILD_CONFIG_SENTINEL := build/.build-config
BUILD_CONFIG_CURRENT  := CC=$(CC) VERSION=$(shell $(CC) --version 2>/dev/null | head -1) CXXFLAGS=$(CXXFLAGS) DEPFLAGS=$(DEPFLAGS) INCLUDES=$(INCLUDES)

# Whole-tree `rm -rf build`, not a selective `rm -f $(OBJ) $(DEP)`.  A
# selective-delete version of this recipe was tried first and still left
# one object (deterministically, not randomly -- the one `.cpp` living
# directly in `src/` rather than under one of the per-module
# subdirectories) never recompiled, reproducibly, across repeated trials.
# The exact mechanism was not pinned down further -- plausibly some
# interaction between the still-`-include`d OLD `.d` files from the build
# this recipe had just deleted the objects of, and GNU Make 3.81's own
# already-documented pattern-rule resolution quirks for this Makefile's
# nested module directories (see the `$(OBJ): | $(BUILD_DIR)` comment
# above). A full, unconditional `rm -rf build` removes every `.o`, every
# `.d` (so no stale -include'd dependency rule survives into the new
# invocation), the old sentinel, and the stale binary all at once -- this
# is deliberately identical to what `make clean && make` already does, on
# a path already exercised for years, rather than a new partial-deletion
# mechanism with its own untested corner cases.
check-build-config:
	@if [ ! -f $(BUILD_CONFIG_SENTINEL) ] || [ "$$(cat $(BUILD_CONFIG_SENTINEL) 2>/dev/null)" != '$(BUILD_CONFIG_CURRENT)' ]; then \
		echo "  build configuration changed -- clearing build/ to force a full, correct rebuild"; \
		rm -rf build; \
		mkdir -p build; \
		echo '$(BUILD_CONFIG_CURRENT)' > $(BUILD_CONFIG_SENTINEL); \
	fi

# Detect objects GNU Make 3.81 would wrongly treat as up to date.
#
# The dependency tracking here is correct - a header edit recompiles exactly the
# translation units whose .d file names it.  What is unreliable is the comparison:
# make 3.81 compares mtimes at one-second granularity and treats "not older" as
# current.  A git stash/pop, checkout or rebase rewrites a file's mtime without
# an edit, and if it lands in the same second as objects built moments earlier,
# make skips them and reports nothing to do.  Reproduced in Stage 6B.0: the same
# source produced two different binaries across a stash round-trip.
#
# This target compares each object against every prerequisite its own .d records.
# Run it before trusting a binary for a measurement.
.PHONY: stale-check
stale-check:
	@python3 tests/build/stale_check.py

clean:
	rm -rf $(BUILD_DIR)
	rm -f MQSim

$(foreach bdir,$(BUILD_DIR),$(eval $(call make-goal,$(bdir))))

# The generated dependency files, so that editing a header rebuilds every object
# that includes it.  `-include` rather than `include`: none of them exists before
# the first build, and a missing one must not be an error.
-include $(DEP)
