# The generator library's own regression suites, included as first-party code.
#
# These are the native suites, byte-identical to their upstream sources.  They
# are plain main() programs with a local check() helper and their own
# "ALL PASS (n failures)" / "FAILURES (n failures)" convention, not MQSim's
# MQSIM-UNIT-TRIGGER / RESULT: PASS convention.  That is deliberate: Stage 5D's
# job was to import them, and rewriting them into the other harness would have
# meant editing the assertions this suite exists to preserve.  They therefore
# live here with their own runner rather than in tests/unit/.
#
# Two things the tests read from the CURRENT WORKING DIRECTORY, which is why
# every recipe below runs from tests/kvgen/ and not from the repository root:
#   traces/conversation_trace.jsonl                 - test_workload (argv[1] is `traces`)
#   measured/routing/gate-capture.routing.jsonl     - test_moe_cache's real-capture gate
#   build/                                          - test_moe_curve writes .test_moe_*.jsonl here
# Both data files are committed beside this Makefile, so the suite needs no
# submodule, no Git LFS and no network.
#
#   make -C tests/kvgen check      build and run everything, assert the outcome
#   make -C tests/kvgen clean
#
# Optimisation level: these suites are built at -O2 so they run at the speed
# they were written for; MQSim's own top-level Makefile sets no -O level by
# default.

CXX       ?= g++
CXXFLAGS  ?= -O2 -std=c++17 -Wall -Wextra
# Kept out of CXXFLAGS for the same reason the top-level Makefile does it: a
# command-line `make CXXFLAGS=...` replaces the file's CXXFLAGS, and that must
# not be able to switch dependency tracking off.
DEPFLAGS  := -MMD -MP

SRC_ROOT  := ../../src
BUILD     := build
INCLUDES  := -I$(SRC_ROOT)

# The generator library, compiled from the in-tree source.  This is a LOCAL
# intermediate archive: it exists only so that eleven translation units are not
# recompiled once per suite, and it is built here from src/kvgen by the rule
# below.  It is deliberately NOT called libkvgen.a - that was the name of the
# archive the old arrangement expected to find in a PARENT repository, and no
# file of that name exists anywhere in MQSim any more.
LIB_SRC := \
	$(SRC_ROOT)/kvgen/trace.cpp \
	$(SRC_ROOT)/kvgen/trace_loader.cpp \
	$(SRC_ROOT)/kvgen/allocator.cpp \
	$(SRC_ROOT)/kvgen/fs_model.cpp \
	$(SRC_ROOT)/kvgen/backend.cpp \
	$(SRC_ROOT)/kvgen/workload.cpp \
	$(SRC_ROOT)/kvgen/gpu_sched.cpp \
	$(SRC_ROOT)/kvgen/moe/moe_trace_loader.cpp \
	$(SRC_ROOT)/kvgen/moe/moe_reuse_curve.cpp \
	$(SRC_ROOT)/kvgen/moe/moe_expert_cache.cpp \
	$(SRC_ROOT)/kvgen/moe/moe_placement.cpp \
	$(SRC_ROOT)/kvgen/moe/moe_workload.cpp

LIB_OBJ := $(patsubst $(SRC_ROOT)/%.cpp,$(BUILD)/%.o,$(LIB_SRC))
LIB     := $(BUILD)/kvgen-tests.a

TESTS := test_allocator test_fs_model test_workload test_write_completion \
         test_moe_curve test_moe_cache test_moe_placement test_moe_workload
BINS  := $(addprefix $(BUILD)/,$(TESTS))

# The traces directory test_workload is handed as argv[1].  It reads
# conversation_trace.jsonl from it.
TRACE_DIR ?= traces

# A session-identifying trace, passed as argv[2], makes the SESSION_CLUSTER
# policy check non-vacuous.  Upstream points this at
# thirdparties/qwen/qwen_coder_blksz_16.jsonl - a Git LFS object inside a
# third-party submodule, which is deliberately NOT imported.  Empty by default,
# which is exactly how the native suite is run when that submodule is absent.
#
# The consequence is recorded and asserted rather than hidden: test_workload
# then reports exactly one failure,
#     [FAIL] and the assertion is NOT vacuous -- the trace identifies sessions
# because the in-repo Mooncake-derived trace carries no session ids and the test
# refuses to report a pass for an assertion that tested nothing.  That is
# defect G-03.  `check` below asserts the failure count is EXACTLY one and that
# it is EXACTLY that assertion, so a real regression cannot hide behind it, and
# supplying SESSION_TRACE=<path> flips the expectation to zero failures.
SESSION_TRACE ?=

ifeq ($(strip $(SESSION_TRACE)),)
  EXPECT_FAIL_test_workload := 1
  EXPECT_FAIL_LINE_test_workload := and the assertion is NOT vacuous
else
  EXPECT_FAIL_test_workload := 0
endif

.PHONY: all check clean
all: $(BINS)

$(LIB): $(LIB_OBJ)
	@mkdir -p $(dir $@)
	ar rcs $@ $^

$(BUILD)/%.o: $(SRC_ROOT)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(INCLUDES) -c -o $@ $<

$(BUILD)/test_%: test_%.cpp $(LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ $< $(LIB)

# Each suite prints its own trailing "ALL PASS (0 failures)" or
# "FAILURES (n failures)".  The runner asserts the EXPECTED number of failures
# per suite rather than merely looking at the exit status, so that neither a new
# failure nor a silently-vanished assertion passes unnoticed.
check: $(BINS)
	@rc=0; total_pass=0; total_fail=0; \
	for t in $(TESTS); do \
	  args=""; want=0; want_line=""; \
	  case "$$t" in \
	    test_write_completion) \
	      args="$(TRACE_DIR)" ;; \
	    test_workload) \
	      args="$(TRACE_DIR) $(SESSION_TRACE)"; \
	      want=$(EXPECT_FAIL_test_workload); \
	      want_line='$(EXPECT_FAIL_LINE_test_workload)' ;; \
	  esac; \
	  log="$(BUILD)/$$t.run"; \
	  if ./$(BUILD)/$$t $$args < /dev/null > "$$log" 2>&1; then :; else :; fi; \
	  pass=`grep -c '\[PASS\]' "$$log" || true`; \
	  fail=`grep -c '\[FAIL\]' "$$log" || true`; \
	  skip=`grep -c '\[SKIP\]' "$$log" || true`; \
	  total_pass=`expr $$total_pass + $$pass`; total_fail=`expr $$total_fail + $$fail`; \
	  if ! grep -qE '^(ALL PASS|FAILURES) \([0-9]+ failures\)$$' "$$log"; then \
	    echo "FAIL  $$t: the suite did not print its completion line (crash or abort?)"; \
	    tail -5 "$$log" | sed 's/^/        | /'; rc=1; continue; \
	  fi; \
	  if [ "$$fail" -ne "$$want" ]; then \
	    echo "FAIL  $$t: $$pass passed, $$fail failed, expected $$want failed"; \
	    grep '\[FAIL\]' "$$log" | sed 's/^/        | /'; rc=1; continue; \
	  fi; \
	  if [ "$$want" -ne 0 ]; then \
	    if ! grep '\[FAIL\]' "$$log" | grep -qF "$$want_line"; then \
	      echo "FAIL  $$t: the expected failure is not the recorded one ($$want_line)"; \
	      grep '\[FAIL\]' "$$log" | sed 's/^/        | /'; rc=1; continue; \
	    fi; \
	    echo "PASS  $$t: $$pass passed, $$fail failed (the recorded G-03 failure), $$skip skipped"; \
	  else \
	    echo "PASS  $$t: $$pass passed, 0 failed, $$skip skipped"; \
	  fi; \
	done; \
	echo "----"; \
	echo "TOTAL $$total_pass passed, $$total_fail failed"; \
	exit $$rc

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
