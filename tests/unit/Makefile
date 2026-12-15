# Focused unit tests for MQSim.
#
# These tests assert properties of the production code that an end-to-end
# simulation run cannot observe.  There are two lanes:
#
#   compile-only  Every assertion is a static_assert and the translation unit is
#                 only syntax-checked, never linked.  The compiler's exit status
#                 is the test result.
#
#   linked        The test source is compiled and linked against a named set of
#                 production translation units and the resulting executable is
#                 run.  A non-zero exit status, an uncaught exception, or a
#                 fatal signal is the test result.
#
# Usage
#   make -C tests/unit
#       Run both lanes against the current source tree.  Non-zero if any test
#       fails to compile, fails to link, or fails at run time.
#
#   make -C tests/unit differential MQSIM_BASELINE_SRC_ROOT=<path-to-other-src>
#       Run both lanes against the current source tree, then re-run them against
#       a second, historical source tree.  Which historical tree is not a free
#       choice: every arm detects a property introduced at some revision, and
#       only a root older than that revision can separate the trees for that
#       arm.  The compile-only arms record theirs in BASELINE_REVISION_<test>;
#       the linked arms assume the much newer revision that
#       TU_INTRODUCED_AFTER_BASELINE describes.  Nothing in this file creates,
#       checks out or otherwise materialises a root -- the variable must name a
#       tree that already exists.  Exits zero only when every test passes
#       against the current tree AND the baseline tree rejects it for the
#       specific reason the test exists to detect:
#         compile-only  the baseline compile fails with the test's expected
#                       diagnostic;
#         linked        the baseline still builds, runs, prints that test's
#                       exact expected trigger line, does NOT print its
#                       completion line, and exits non-zero.  A baseline build
#                       failure is reported as NOT a valid differential, because
#                       a test that cannot be compiled against the baseline
#                       demonstrates nothing about its behaviour; and a baseline
#                       run that printed its completion line is a failure too,
#                       because its assertions all held and only something later
#                       ended the process.  No particular exit code or signal
#                       number is required or pinned.
#
# Override CXX or MQSIM_SRC_ROOT on the command line to retarget either.
#
# No build artifact is ever written under tests/unit/ or anywhere else in the
# repository: linked executables and logs go to a fresh mktemp directory that is
# removed when the target finishes.

TEST_DIR       := $(dir $(lastword $(MAKEFILE_LIST)))
MQSIM_SRC_ROOT ?= $(abspath $(TEST_DIR)../../src)
CXX            ?= g++
CXXSTD         ?= -std=c++17

# This used to default to -w (total suppression), because the
# production headers emitted a large volume of -Wall/-Wextra/-Wpedantic
# warnings that would have buried the assertion under test. Production is
# now warning-clean under those same flags, so that premise no longer
# holds, and -w would otherwise be hiding compiler output the project's
# zero-warnings mandate requires to stay visible. Compiling under the
# project's own flags is also what makes this suite one of the mandatory
# zero-warnings matrix cells.
CXXWARN        ?= -Wall -Wextra -Wpedantic

MODULES := host host/IOFlows communication split_ftl nvm_chip \
           nvm_chip/FlashMemory storage_subsystem sim ssd utils .

INCLUDES          = $(addprefix -I$(MQSIM_SRC_ROOT)/,$(MODULES))
BASELINE_INCLUDES = $(addprefix -I$(MQSIM_BASELINE_SRC_ROOT)/,$(MODULES))

COMPILE          = $(CXX) $(CXXSTD) $(CXXWARN) $(INCLUDES) -fsyntax-only
BASELINE_COMPILE = $(CXX) $(CXXSTD) $(CXXWARN) $(BASELINE_INCLUDES) -fsyntax-only

LINK             = $(CXX) $(CXXSTD) $(CXXWARN) $(INCLUDES)
BASELINE_LINK    = $(CXX) $(CXXSTD) $(CXXWARN) $(BASELINE_INCLUDES)

# Extra compiler flags for ONE test.  Every other test gets an empty string, and
# nothing outside this file is affected: the production Makefile sets its own
# CXXFLAGS, and the nvme/zns suites compile nothing at all -- they run the
# already-built binary.
#
# test_builder_gcwl_binding reads four members of the GC/WL unit the real builder
# constructed.  They are protected (and Utils::RandomGenerator::seed is private),
# and the object is one production code made, so no test subclass can reach them.
# -fno-access-control is a C++ dialect option of both GCC and Clang that turns off
# the compile-time access check in this translation unit only; it alters no
# declaration, no class layout and no production interface, so N-46 needed no
# observability API.  `#define private public` was rejected instead of chosen:
# these headers pull in <list>, <queue>, <random>, <set> and <vector>, so the
# macro would redefine access inside the standard library's own headers and give
# this TU a different view of those classes from the one every production object
# was compiled with.
EXTRA_test_builder_gcwl_binding := -fno-access-control

# test_physical_config_provenance_scenario_stability reads FTL::preconditioning_seed
# and GCAndWLUnitBase::random_generator.seed directly, exactly like
# test_builder_gcwl_binding above, for the same reason: both are protected
# (private, for random_generator), and the objects under test are built by
# the real builder, so no test subclass can reach them.
EXTRA_test_physical_config_provenance_scenario_stability := -fno-access-control

# test_precondition_shared_plane_invariant reaches into
# AddressMappingUnitPageLevel::domains (private) and AddressMappingDomain's
# GlobalMappingTable entries to locate a real mapped LPA and inject the
# corruption its negative half asserts VerifyPreconditionedState still
# catches. VerifyPreconditionedState itself is public and is not why this
# flag is needed; the test's own direct state inspection is.
EXTRA_test_precondition_shared_plane_invariant := -fno-access-control

# test_zns_global_address_correctness reaches into FlashBlockManagerZNS's
# private zone_block_map_ and AddressMappingUnitZNS's private zone_manager_
# directly, to inspect physical block ownership and drive a reset the
# existing Zone_Mgmt_Script timing cannot express after real data exists.
EXTRA_test_zns_global_address_correctness := -fno-access-control

# test_zns_write_pointer_admission reaches into FlashBlockManagerZNS's private
# zone_block_map_/plane_manager (to confirm a rejected admission moved no
# backend bookkeeping) and AddressMappingUnitZNS's private zone_manager_
# (same access path as the global-address test above).
EXTRA_test_zns_write_pointer_admission := -fno-access-control

# test_zns_stripe_group_mapping (P2-R3.4c) calls FlashBlockManagerZNS's
# private getAddressFromLPA/ResetZone directly and inspects zone_block_map_,
# to verify zone-to-physical-stripe-group assignment without needing a full
# host-to-flash write path.
EXTRA_test_zns_stripe_group_mapping := -fno-access-control

# test_zns_read_allocation_defect (P2-R3.4d.1) calls FlashBlockManagerZNS's
# private getAddressFromLPA/AllocateBlockPageForNonexistingUserRead directly
# and inspects the plane's Free_block_pool/zone_block_map_, to confirm a read
# of an unmapped logical page never allocates a physical block.
EXTRA_test_zns_read_allocation_defect := -fno-access-control

# test_zns_deferred_physical_erase (Task L) calls FlashBlockManagerBase's
# protected readTransactionIssued directly (to simulate a nonzero outstanding
# count on a block uninvolved in the reset under test, without driving a real
# in-flight PHY transaction) and inspects Free_block_pool entries' Erase_count
# directly to confirm wear accounting increments exactly once per completed
# erase.
EXTRA_test_zns_deferred_physical_erase := -fno-access-control

# test_write_staging_capacity_invariants (Task M) calls DataCacheManagerBase's
# protected handleUserRequestArrivedSignal and reaches into
# DataCacheManagerFlashSimple's private staging_sram_occupied_bytes/
# staging_dram_occupied_bytes/staging_pool_of_transaction directly, on the
# real production object a real StorageSubsystemBuilder-built device
# constructs -- no production accessor is added for this.
EXTRA_test_write_staging_capacity_invariants := -fno-access-control

# test_fdp_multi_producer_placement reaches into FlashBlockManagerFDP's private
# plane_manager state directly, to confirm physical block co-location/
# separation independently of a transaction's own self-reported address, and
# to confirm old-page invalidation on an overwrite (P2.4 Stage A).
EXTRA_test_fdp_multi_producer_placement := -fno-access-control

# test_fdp_multi_producer_phase_gating reaches into
# IOFlowMultiProducerSynthetic's private producers_ vector directly, to
# simulate a producer's own request completions (incrementing serviced_count)
# without a real device, so pickProducer's drain-aware phase gate (P2.4 Stage
# B1) can be exercised at every intermediate drain state.
EXTRA_test_fdp_multi_producer_phase_gating := -fno-access-control

# test_fdp_multi_producer_provenance reaches into
# IOFlowMultiProducerSynthetic's private request_producer_index_/producers_
# (to identify a generated request's real producer and simulate its
# completion) and FlashBlockManagerFDP's private plane_manager (to confirm
# invalidation independently of this test's own provenance map), combining a
# real generator with the real AssignPpaAndDispatch path (P2.4 Stage B1).
EXTRA_test_fdp_multi_producer_provenance := -fno-access-control

# test_fdp_multi_producer_placement_configs reaches into
# IOFlowMultiProducerSynthetic's private request_producer_index_/producers_
# (same reasons as test_fdp_multi_producer_provenance) to compare the
# three-producer Figure-5 shape's physical placement across the four Stage B1
# placement configurations (shared-RUH, MixedFDP, separate-RUH, conventional).
EXTRA_test_fdp_multi_producer_placement_configs := -fno-access-control

# test_n09_no_device_singleton asks whether a PRIVATE static data member exists.
# Access checking is part of template substitution, so an ordinary detector
# answers "absent" for "inaccessible" and would pass against a tree that still
# has the member.  The flag is what makes the question "does it exist".  Only
# type traits are evaluated in that translation unit and nothing is linked, so
# the standard-library caveat above does not bite: no object in it is compared
# against one compiled normally.
EXTRA_test_n09_no_device_singleton := -fno-access-control

COMPILE_ONLY := test_polymorphic_destruction test_memory_transfer_info_init test_n07_request_queue_key_type \
                test_n09_no_device_singleton test_n13_physical_page_address_copy \
                test_dpu_dram_policy_independence

# Linked tests come in two classifications.  A differential test asserts a
# property the baseline source tree lacks, so it can be built there and is
# expected to fail at run time.  A current-only test exercises an API that does
# not exist in the baseline at all: it cannot be compiled there, and since a
# baseline build failure is never accepted as evidence of a behavioural
# difference, the differential target must not attempt it.  Both classifications
# run in the ordinary check.
LINKED_DIFFERENTIAL := \
	test_overfull_write_cmt_readmission \
	test_mapping_writeback_placement_identity \
	test_translation_page_range_contract \
	test_fdp_initial_isolation_seal \
	test_device_parameter_key_roundtrip \
	test_builder_gcwl_binding \
	test_physical_config_provenance_scenario_stability \
	test_flash_write_placement_contract \
	test_nonexisting_read_page_ownership \
	test_nonexisting_read_mapping_identity \
	test_static_wl_erase_spread \
	test_static_wl_victim_eligibility \
	test_phy_suspend_bookkeeping \
	test_oneshot_replacement_block_type \
	test_translation_directory_bounds \
	test_overfull_drain_gc_barrier \
	test_gc_overfull_resurrection \
	test_oneshot_seal_page_accounting \
	test_oneshot_seal_erase_conservation \
	test_nvm_transaction_transfer_accumulator \
	test_completion_identifier_validation \
	test_tsu_queue_ownership \
	test_queue_probe_contract \
	test_tsu_priority_fallback \
	test_tsu_priority_per_channel_release \
	test_backend_write_dma_association \
	test_q05_zero_execution_page_movement_average \
	test_component_callback_isolation \
	test_host_completion_queue_identity \
	test_plane_allocation_groups \
	test_ftl_preconditioning_seed \
	test_background_occupancy_contract \
	test_random_generator_seed \
	test_erase_histogram_ownership \
	test_two_live_ftls \
	test_block_pool_page_vector \
	test_host_stream_manager_ownership

# test_write_completion_stale_timer drives the NVMe write-completion coalescing
# API, none of which exists at the historical baseline.
#
# test_pcie_read_completion_identity builds the per-command write-data address
# with NVMeWriteDataAddress and reads RequestFetchUnitNVMe::PendingPcieReadCount.
# Neither symbol exists at the historical baseline, so the test cannot be
# compiled there and the differential target must not attempt it.
# test_flow_parameter_parsing calls IOFlowParameterSetSynthetic::ParseUnsigned64,
# which does not exist at the historical baseline.
#
# test_device_stats_ownership names DeviceStats and FTL::Statistics.  Neither
# exists before the per-device statistics fix, so it cannot be compiled against
# the baseline, and a build failure there would be no evidence about behaviour.
# The tree-to-tree evidence for that fix is the multi-device NVMe comparison
# recorded in the commit message instead.
#
# test_address_mapping_geometry names Utils::LogicalAddressPartition and builds
# an AddressMappingUnitPageLevel with it, and that type and that constructor
# parameter are what the per-device geometry fix introduces.  The pre-fix
# behaviour it exists to rule out is recorded in the commit message, measured
# with a throwaway probe against the parent tree.
#
# test_cache_mode_ownership passes a std::vector<Caching_Mode> to a cache
# manager's constructor, which before this fix took a raw pointer to the array
# it then published in a class-static.  The pre-fix behaviour is likewise
# recorded in the commit message, measured with a probe against the parent.
# test_n62_waiting_reservation_pin calls CachedMappingTable::EvictOneSlot, whose
# signature the N-62 repair changes (it now reports whether it found a victim), and
# names MappingEntryRequestResult and Transactions_waiting_for_cmt_slot.  None of
# those exists at the historical baseline, so the test cannot be compiled there and
# a build failure would be no evidence about behaviour.  The pre-fix behaviour it
# rules out is recorded in the commit message, measured with a probe against the
# parent tree: 98 orphaned host transactions at 8 CMT slots, 469 at 1 slot.
# test_q08_execution_time_sentinel drives the production
# InputStreamManagerBase::UpdateTransactionStatistics with a transaction that
# never executed.  Against the historical baseline it would still compile, but
# the guard it exists to pin is what this stage adds, so it is current-tree only
# and the pre-fix behaviour is recorded in the commit message instead: the
# consumer added UINT64_MAX to the execution sum and wrapped the waiting sum.
# test_rga_fallback_victim_selection drives GCAndWLUnitPageLevel::CheckGcRequired's
# RGA branch with a real, seeded Utils::RandomGenerator (A5.7 Stage A).  Against
# the historical baseline it would still compile and link -- the fallback this
# test exists to pin is new production logic inside an existing function, not a
# new symbol -- but its central assertion (scenario A: an eligible block RGA's own
# sample never drew is admitted anyway) is exactly the behaviour the baseline does
# not have, so it is listed current-tree-only rather than differential: the
# differential target's PASS/FAIL contract expects a CURRENT pass and a BASELINE
# refusal signalled by a specific trigger line this test does not use that
# mechanism for.  The baseline-vs-current contrast for this fix is recorded
# directly in the test's own scenario A/F/H/I assertions, each of which is a
# documented FAIL when linked and run against an unmodified 924c601 tree.
LINKED_CURRENT_ONLY := \
	test_host_request_splitting \
	test_sata_hba_integration \
	test_sata_ncq_capacity \
	test_nvme_queue_capacity \
	test_nvme_pending_fetch_backlog \
	test_physical_command_pending_snapshot \
	test_nvme_queue_addressing \
	test_pslc_capacity_model \
	test_pslc_block_mode_technology \
	test_pslc_physical_operations \
	test_pslc_live_dispatch \
	test_pslc_foldback_migration \
	test_n03_wl_page_movement_count \
	test_pslc_foldback_concurrency \
	test_pslc_foldback_sustained \
	test_pslc_foldback_tlc \
	test_pslc_foldback_nonrevisited \
	test_pslc_foldback_adversarial \
	test_pslc_foldback_liveness_sustained \
	test_pslc_foldback_completion_trigger \
	test_fdp_pslc_ownership_invariants \
	test_pslc_pool_routing \
	test_fdp_pslc_frontier_shell \
	test_fdp_pslc_lazy_acquisition \
	test_fdp_pslc_foldback_migration \
	test_fdp_no_hint_placement \
	test_n05_short_term_average_guard \
	test_n07_equal_arrival_time_requests \
	test_n61_free_block_credits \
	test_n63_gc_relocation_with_reservation \
	test_q08_execution_time_sentinel \
	test_n62_waiting_reservation_pin \
	test_ruh_copy_provenance \
	test_tsu_prepared_oneshot_hold \
	test_tsu_oneshot_seal_ownership \
	test_gc_erase_completion_invariant \
	test_gc_wl_erase_bookkeeping \
	test_tsu_dispatch_reentrancy \
	test_steady_state_solver \
	test_random_gc_steady_state_distribution \
	test_preconditioning_selector \
	test_jbof_stripe_mapping \
	test_dpu_stripe_unit_mapping \
	test_dpu_jbof_ownership_lifecycle \
	test_write_completion_stale_timer \
	test_pcie_read_completion_identity \
	test_flow_parameter_parsing \
	test_device_stats_ownership \
	test_address_mapping_geometry \
	test_cache_mode_ownership \
	test_kv_session_flow \
	test_address_layout_seed \
	test_kv_prefix_exhaustion \
	test_onfi_timing_profiles \
	test_device_parameter_onfi_config \
	test_sca_channel_arbiter \
	test_rga_fallback_victim_selection \
	test_random_p_victim_eligibility \
	test_gc_retry_exhaustion_safety \
	test_rga_bounded_victim_sample \
	test_fifo_victim_admission_safety \
	test_moe_random_placement_seed \
	test_precondition_shared_plane_invariant \
	test_zns_global_address_correctness \
	test_zns_write_pointer_admission \
	test_zns_stripe_group_mapping \
	test_zns_read_allocation_defect \
	test_zns_deferred_physical_erase \
	test_write_staging_capacity_invariants \
	test_fdp_multi_producer_placement \
	test_fdp_multi_producer_scheduler \
	test_fdp_multi_producer_phase_gating \
	test_fdp_multi_producer_provenance \
	test_fdp_multi_producer_placement_configs \
	test_phase_barrier_unresolved_deadlock \
	test_engine_initialization_order \
	test_rng_half_open_boundary \
	test_pslc_wordline_identity \
	test_oneshot_expiration_deadline_match \
	test_trace_based_fdp_placement_propagation \
	test_hostio_request_placement_default \
	test_synthetic_inter_arrival_time

LINKED := $(LINKED_DIFFERENTIAL) $(LINKED_CURRENT_ONLY)

# The one diagnostic each compile-only test must produce when compiled against a
# source tree that lacks the property it asserts.  A baseline rejection for any
# other reason is not evidence of a differential and fails the target.  These are
# extended regular expressions matched against the compiler's own wording, so
# override them if you retarget CXX to a compiler that phrases them differently.
EXPECT_test_polymorphic_destruction ?= must therefore have a virtual destructor
EXPECT_test_memory_transfer_info_init ?= read of uninitialized object|accessing uninitialized member|is not usable in a constant expression
EXPECT_test_n07_request_queue_key_type ?= not by the simulation-time type
EXPECT_test_n09_no_device_singleton ?= must not keep a process-wide pointer to an instance of itself
EXPECT_test_n13_physical_page_address_copy ?= must be the memberwise copy the compiler generates

# The newest revision whose source tree still LACKS the property each
# compile-only test asserts, and therefore the newest baseline root that can
# still distinguish the two trees for that arm.  A later root compiles the test
# successfully, which the differential target reports as a failure because an
# arm that accepts both trees is evidence of nothing.
#
# Both properties were introduced by the same commit, d796d19 ("fix 'Write-data
# DMA with no pending host write request.' bug in DMA"): `git log --all -S` over
# `virtual ~SimObject` in src/sim/SimObject.h and over the MemoryTransferInfo
# default member initializers in src/ssd/DataCacheFlash.h each return that one
# commit and no other.  Its parent, 09c80b2, is consequently the unique newest
# distinguishing baseline for both arms, and is recorded here rather than
# materialised: this Makefile never creates a worktree or checks anything out.
#
# These revisions are MUCH older than the revision the linked lane's TU_ lists
# assume (see TU_INTRODUCED_AFTER_BASELINE below).  One source root does not
# serve both lanes; run the target once per root when both lanes are wanted.
BASELINE_REVISION_test_polymorphic_destruction ?= 09c80b2
BASELINE_REVISION_test_memory_transfer_info_init ?= 09c80b2

# N-07 is far more recent than the other two: the host software request queues
# were keyed by sim_time_type until 1eb4240, so any root at or before it still
# distinguishes this arm.  That is a third distinct requirement, which is why
# the revision is recorded per test rather than once for the lane.
BASELINE_REVISION_test_n07_request_queue_key_type ?= 1eb4240

# N-09's dead singleton survived from 09c80b2 until d2dcc7f, so any root at or
# before d2dcc7f distinguishes this arm -- including the two much older roots
# the first two arms need.
BASELINE_REVISION_test_n09_no_device_singleton ?= d2dcc7f

# N-13's hand-written copy constructor survived from 09c80b2 until f00936a.
BASELINE_REVISION_test_n13_physical_page_address_copy ?= f00936a

# Each linked test prints a trigger line, flushed, immediately before it enters
# the production call whose behaviour the differential depends on.  The exact
# whole line is recorded here and matched with grep -Fqx, so that a baseline
# runtime failure is credited only when it happened at or after that specific
# call.  A generic prefix match would also accept a failure during an earlier,
# unrelated case, which is not evidence about the behaviour under test.
#
# A linked test also prints the exact whole line "RESULT: PASS" when, and only
# when, every one of its assertions held.  That line is what distinguishes a
# genuine pass from a process that merely happened to exit zero.
EXPECT_TRIGGER_test_tsu_queue_ownership := MQSIM-UNIT-TRIGGER issueCommandToChip both_queues_contribute
EXPECT_TRIGGER_test_q08_execution_time_sentinel := MQSIM-UNIT-TRIGGER InputStreamManagerBase::UpdateTransactionStatistics an_unset_execution_time_contributes_zero_and_never_arithmetic
EXPECT_TRIGGER_test_nvm_transaction_transfer_accumulator := MQSIM-UNIT-TRIGGER NVMTransaction::NVMTransaction transfer_time_accumulator_starts_at_zero
EXPECT_TRIGGER_test_queue_probe_contract := MQSIM-UNIT-TRIGGER QueueProbe::DequeueRequest remove_unrecorded
EXPECT_TRIGGER_test_gc_erase_completion_invariant := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::handleTransactionServicedSignalFromPHY untracked_erase_completion_fails_explicitly
EXPECT_TRIGGER_test_translation_directory_bounds := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::SetBarrierForAccessingPhysicalBlock translation_directory_index_is_range_checked
EXPECT_TRIGGER_test_flash_write_placement_contract := MQSIM-UNIT-TRIGGER NVMTransactionFlashWR every_constructor_taking_a_placement_identifier_stores_it
EXPECT_TRIGGER_test_ruh_copy_provenance := MQSIM-UNIT-TRIGGER DeviceStats::RecordGcPageCopy gc_copies_are_filed_under_the_cleaned_blocks_own_handle
EXPECT_TRIGGER_test_nonexisting_read_page_ownership := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::AllocateBlockPageForNonexistingUserRead allocated_page_is_published_to_the_transaction
EXPECT_TRIGGER_test_nonexisting_read_mapping_identity := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::onlineCreateEntryForReads unmapped_read_maps_to_the_page_allocated_for_it
EXPECT_TRIGGER_test_n61_free_block_credits := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::onlineCreateEntryForReads free_block_credits_are_preserved_under_runtime_pressure
EXPECT_TRIGGER_test_n63_gc_relocation_with_reservation := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::AllocateNewPageForGc gc_relocation_does_not_disturb_an_in_flight_mapping_reservation
EXPECT_TRIGGER_test_n62_waiting_reservation_pin := MQSIM-UNIT-TRIGGER CachedMappingTable::EvictOneSlot an_in_flight_mapping_reservation_is_never_an_eviction_victim
EXPECT_TRIGGER_test_overfull_write_cmt_readmission := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane parked_write_is_readmitted_to_the_cmt_before_retranslation
EXPECT_TRIGGER_test_mapping_writeback_placement_identity := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::generateFlashWritebackRequestForMappingData translation_writeback_carries_the_internal_placement_identity
EXPECT_TRIGGER_test_translation_page_range_contract := MQSIM-UNIT-TRIGGER AddressMappingDomain::AddressMappingDomain total_translation_pages_no_is_the_highest_valid_mvpn
EXPECT_TRIGGER_test_fdp_initial_isolation_seal := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::SealOneShotWordline seal_addresses_the_frontier_the_gc_allocator_used
EXPECT_TRIGGER_test_device_parameter_key_roundtrip := MQSIM-UNIT-TRIGGER DeviceParameterSet::DeserializeFromXml canonical_suspend_erase_time_for_read_key_is_accepted
EXPECT_TRIGGER_test_builder_gcwl_binding := MQSIM-UNIT-TRIGGER StorageSubsystemBuilder::buildSSDDevice gcwl_receives_configured_wearleveling_and_seed
EXPECT_TRIGGER_test_physical_config_provenance_scenario_stability := MQSIM-UNIT-TRIGGER StorageSubsystemBuilder::BuildStorageSubsystem repeated_scenarios_digest_identically
EXPECT_TRIGGER_test_static_wl_erase_spread := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::GetMinMaxEraseDifference spread_is_measured_in_erase_counts
EXPECT_TRIGGER_test_static_wl_victim_eligibility := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::runStaticWearleveling victim_is_the_coldest_eligible_block
EXPECT_TRIGGER_test_nvme_queue_addressing := MQSIM-UNIT-TRIGGER TryDecodeNVMeDoorbell queue_addresses_are_computed_not_tabulated
EXPECT_TRIGGER_test_pslc_capacity_model := MQSIM-UNIT-TRIGGER PslcCapacity::ComputeEffectiveCapacity reservation_rounds_up_not_half_up
EXPECT_TRIGGER_test_pslc_block_mode_technology := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::IsBlockFullyWritten technology_is_the_devices_own_not_a_qlc_default
EXPECT_TRIGGER_test_pslc_physical_operations := MQSIM-UNIT-TRIGGER FlashChip::GetCommandExecutionLatencyForMode pslc_mode_selects_the_mandatory_explicit_latencies_native_is_unchanged
EXPECT_TRIGGER_test_pslc_live_dispatch := MQSIM-UNIT-TRIGGER NVMPHYONFINVDDR2::SendCommandToChip a_real_unstubbed_dispatch_schedules_pslc_mode_at_the_mandatory_explicit_latency
EXPECT_TRIGGER_test_pslc_foldback_migration := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired a_real_foldback_episode_migrates_reclaims_and_the_block_is_reused
EXPECT_TRIGGER_test_pslc_foldback_concurrency := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::isLpaLockedForGc a_real_inflight_foldback_episode_locks_only_its_own_lpas_and_releases_them_on_completion
EXPECT_TRIGGER_test_pslc_foldback_sustained := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired a_sustained_workload_fills_reclaims_and_refills_pslc_repeatedly_without_stalling
EXPECT_TRIGGER_test_pslc_foldback_tlc := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired a_real_foldback_episode_on_a_tlc_device_migrates_reclaims_and_the_block_is_reused
EXPECT_TRIGGER_test_pslc_foldback_nonrevisited := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired a_never_revisited_workload_still_reclaims_pslc_and_reopens_admission
EXPECT_TRIGGER_test_pslc_foldback_adversarial := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::isLpaLockedForGc the_ten_adversarial_foldback_concurrency_scenarios_hold_under_a_real_stack
EXPECT_TRIGGER_test_pslc_foldback_liveness_sustained := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired sustained_liveness_holds_across_multiple_planes_and_both_tlc_and_qlc
EXPECT_TRIGGER_test_pslc_foldback_completion_trigger := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::handleTransactionServicedSignalFromPHY the_completion_triggered_foldback_recheck_holds_ten_targeted_properties
EXPECT_TRIGGER_test_fdp_pslc_ownership_invariants := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite fdp_pslc_ownership_invariants_hold_under_migration_time_snapshots
EXPECT_TRIGGER_test_pslc_pool_routing := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite pslc_admission_routes_to_the_reserved_pool_until_exhaustion_then_falls_back_to_native
EXPECT_TRIGGER_test_fdp_pslc_frontier_shell := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::initializeBookkeepingData pslc_data_wf_shell_allocated_and_inert
EXPECT_TRIGGER_test_fdp_pslc_lazy_acquisition := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite lazy_per_ruh_pslc_acquisition_and_routing
EXPECT_TRIGGER_test_fdp_pslc_foldback_migration := MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired fdp_foldback_preserves_ruh_identity_and_no_cross_ruh_mixing
EXPECT_TRIGGER_test_fdp_no_hint_placement := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::ResolveForegroundPlacementIdentifier no_hint_placement_resolution_and_idempotency
EXPECT_TRIGGER_test_phy_suspend_bookkeeping := MQSIM-UNIT-TRIGGER ChipBookKeepingEntry::PrepareSuspend one_suspend_removes_exactly_one_active_die
EXPECT_TRIGGER_test_q05_zero_execution_page_movement_average := MQSIM-UNIT-TRIGGER FTL::ReportResultsInXML page_movement_average_guards_zero_executions
EXPECT_TRIGGER_test_oneshot_replacement_block_type := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::SealOneShotWordline replacement_frontier_keeps_its_block_type
EXPECT_TRIGGER_test_overfull_drain_gc_barrier := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane overfull_drain_honours_the_gc_lpa_barrier
EXPECT_TRIGGER_test_oneshot_seal_erase_conservation := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::AddErasedBlockToPool one_shot_abandoned_pages_return_to_the_free_pool
EXPECT_TRIGGER_test_oneshot_seal_page_accounting := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::SealOneShotWordline abandoned_pages_are_invalidated_in_the_block
EXPECT_TRIGGER_test_gc_wl_erase_bookkeeping := MQSIM-UNIT-TRIGGER FlashBlockManagerBase::GCWLStarted marks_the_given_address_only
EXPECT_TRIGGER_test_tsu_dispatch_reentrancy := MQSIM-UNIT-TRIGGER TSUBase::dispatch nested_dispatch_does_not_alias_outer_command
EXPECT_TRIGGER_test_tsu_prepared_oneshot_hold := MQSIM-UNIT-TRIGGER TSUBase::dispatchOneShotForChip unissuable_oneshot_bundle_is_held_verbatim_and_issued_once
EXPECT_TRIGGER_test_tsu_oneshot_seal_ownership := MQSIM-UNIT-TRIGGER TSUBase::dispatchOneShotForChip reentrant_seal_does_not_strand_a_stolen_transaction_in_the_outer_bundle
EXPECT_TRIGGER_test_steady_state_solver := MQSIM-UNIT-TRIGGER Euler_estimation stable_low_rho_steady_state
EXPECT_TRIGGER_test_random_gc_steady_state_distribution := MQSIM-UNIT-TRIGGER ComputeRandomGcSteadyStateDistribution equation_15_matches_independent_reference
EXPECT_TRIGGER_test_random_p_victim_eligibility := MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired random_p_excludes_all_valid_candidates_from_ordinary_victim_selection
EXPECT_TRIGGER_test_gc_retry_exhaustion_safety := MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired retry_exhaustion_never_admits_an_unsafe_candidate
EXPECT_TRIGGER_test_fifo_victim_admission_safety := MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired fifo_never_admits_an_unsafe_history_head
EXPECT_TRIGGER_test_preconditioning_selector := MQSIM-UNIT-TRIGGER PreconditioningSelector bijective_bounded_memory_selection
EXPECT_TRIGGER_test_jbof_stripe_mapping := MQSIM-UNIT-TRIGGER DpuPageSplitter page_decomposition_and_stripe_mapping
EXPECT_TRIGGER_test_dpu_stripe_unit_mapping := MQSIM-UNIT-TRIGGER DpuPageSplitter stripe_unit_mapping
EXPECT_TRIGGER_test_completion_identifier_validation := MQSIM-UNIT-TRIGGER IOFlowBase completion_identifier_names_a_live_request
EXPECT_TRIGGER_test_tsu_priority_fallback := MQSIM-UNIT-TRIGGER TSUPriorityOutOfOrder::getNextReadServiceQueue read_low_only
EXPECT_TRIGGER_test_tsu_priority_per_channel_release := MQSIM-UNIT-TRIGGER TSUPriorityOutOfOrder::~TSUPriorityOutOfOrder per_channel_user_queue_arrays_are_fully_released
EXPECT_TRIGGER_test_write_completion_stale_timer := MQSIM-UNIT-TRIGGER HostInterfaceNVMe::ExecuteSimulatorEvent stale_write_completion_timer
EXPECT_TRIGGER_test_backend_write_dma_association := MQSIM-UNIT-TRIGGER DeviceManagerBackendQueuePair::ReadMessagePayload write_data_association
EXPECT_TRIGGER_test_pcie_read_completion_identity := MQSIM-UNIT-TRIGGER PCIe read completion identity routing_and_correlation
EXPECT_TRIGGER_test_component_callback_isolation := MQSIM-UNIT-TRIGGER component callbacks owning_instance_isolation
EXPECT_TRIGGER_test_host_completion_queue_identity := MQSIM-UNIT-TRIGGER host completion queue identity sq_id_names_local_queue
EXPECT_TRIGGER_test_flow_parameter_parsing := MQSIM-UNIT-TRIGGER IOFlowParameterSetSynthetic::DeserializeFromXml bandwidth_width
EXPECT_TRIGGER_test_synthetic_inter_arrival_time := MQSIM-UNIT-TRIGGER IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec sub_one_request_per_second_is_not_a_zero_divisor
EXPECT_TRIGGER_test_plane_allocation_groups := MQSIM-UNIT-TRIGGER PlaneBookKeepingType allocation_group_count_is_set
EXPECT_TRIGGER_test_ftl_preconditioning_seed := MQSIM-UNIT-TRIGGER FTL::FTL preconditioning_seed_initialised
EXPECT_TRIGGER_test_random_generator_seed := MQSIM-UNIT-TRIGGER RandomGenerator stream_depends_on_seed
EXPECT_TRIGGER_test_erase_histogram_ownership := MQSIM-UNIT-TRIGGER Stats block_erase_histogram_is_per_device
EXPECT_TRIGGER_test_two_live_ftls := MQSIM-UNIT-TRIGGER FTL::~FTL two_live_instances_destroyed_in_either_order
EXPECT_TRIGGER_test_block_pool_page_vector := MQSIM-UNIT-TRIGGER BlockPoolSlotType page_vector_extent_is_per_device
EXPECT_TRIGGER_test_address_mapping_geometry := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel address_partition_is_per_device
EXPECT_TRIGGER_test_cache_mode_ownership := MQSIM-UNIT-TRIGGER DataCacheManagerBase caching_mode_is_instance_owned
EXPECT_TRIGGER_test_kv_session_flow := MQSIM-UNIT-TRIGGER IOFlowKVSession closed_loop_layer_state_machine
EXPECT_TRIGGER_test_address_layout_seed := MQSIM-UNIT-TRIGGER IOFlowKVSession address_layout_seed_permutation
EXPECT_TRIGGER_test_kv_prefix_exhaustion := MQSIM-UNIT-TRIGGER IOFlowKVSession prefix_address_space_exhaustion_is_refused
EXPECT_TRIGGER_test_host_stream_manager_ownership := MQSIM-UNIT-TRIGGER HostInterfaceBase owning_pointers_start_null
EXPECT_TRIGGER_test_device_stats_ownership := MQSIM-UNIT-TRIGGER FTL::ReportResultsInXML statistics_are_per_device
EXPECT_TRIGGER_test_precondition_shared_plane_invariant := MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::VerifyPreconditionedState shared_plane_accounting_p2_2
EXPECT_TRIGGER_test_zns_global_address_correctness := MQSIM-UNIT-TRIGGER AddressMappingUnitZNS::AllocateAddressPreconditioning global_address_correctness_p2_5
EXPECT_TRIGGER_test_zns_write_pointer_admission := MQSIM-UNIT-TRIGGER ZoneManager::AdmitAndCommitNativeUserWrite write_pointer_admission_p2_6
EXPECT_TRIGGER_test_fdp_multi_producer_placement := MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::managementId fdp_multi_producer_physical_placement_p2_4_stage_a
EXPECT_TRIGGER_test_fdp_multi_producer_scheduler := MQSIM-UNIT-TRIGGER IOFlowMultiProducerSynthetic::GenerateNextRequest fdp_multi_producer_scheduler_determinism_p2_4_stage_a
EXPECT_TRIGGER_test_fdp_multi_producer_phase_gating := MQSIM-UNIT-TRIGGER IOFlowMultiProducerSynthetic::pickProducer fdp_multi_producer_phase_gating_p2_4_stage_b1
EXPECT_TRIGGER_test_fdp_multi_producer_provenance := MQSIM-UNIT-TRIGGER AddressMappingUnitBase::AssignPpaAndDispatch fdp_multi_producer_physical_provenance_p2_4_stage_b1
EXPECT_TRIGGER_test_fdp_multi_producer_placement_configs := MQSIM-UNIT-TRIGGER IOFlowMultiProducerSynthetic::GenerateNextRequest fdp_multi_producer_placement_configs_p2_4_stage_b1
EXPECT_TRIGGER_test_phase_barrier_unresolved_deadlock := MQSIM-UNIT-TRIGGER Engine::StartSimulation unresolved_phase_barrier_at_event_queue_exhaustion
EXPECT_TRIGGER_test_engine_initialization_order := MQSIM-UNIT-TRIGGER registration_order_drives_initialization_passes
EXPECT_TRIGGER_test_rng_half_open_boundary := MQSIM-UNIT-TRIGGER ClampToHalfOpenUnitInterval clamps_only_the_invalid_endpoint
EXPECT_TRIGGER_test_pslc_wordline_identity := MQSIM-UNIT-TRIGGER TSUBase::makeWordlineKey physical_wordline_identity_not_bundle_size
EXPECT_TRIGGER_test_oneshot_expiration_deadline_match := MQSIM-UNIT-TRIGGER TSUBase::handleOneShotExpirationEvent obsolete_event_deadline_mismatch_is_a_no_op
RESULT_PASS_LINE := RESULT: PASS

# Production translation units required by each linked test.
#
# test_tsu_queue_ownership drives TSUBase::issueCommandToChip:
#   TSUBase                  the function under test
#   NVMPHYONFINVDDR2         the controller type TSUBase holds, and the base of
#                            the test's recording stub
#   NVMPHYONFI, NVMPHYBase   bases of NVMPHYONFINVDDR2
#   Stats                    static counters referenced by the controller
#   Flash_Transaction_Queue  the source queues, whose Remove is the operation
#                            whose ownership is under test
#   QueueProbe               the per-queue statistics the removal updates
#   NVMTransactionFlashRD    the transactions being dispatched
#   NVMTransactionFlash      base of the transactions
#   FlashChip, Die,          the chip model the controller's bookkeeping
#   Plane, Block             instantiates
#   Engine, EventTree        NVMTransaction and QueueProbe read the simulator
#                            clock during construction and accounting
#   XMLWriter                the queue and probe reporting entry points
#   LogicalAddressPartitioningUnit  referenced by Engine::Reset
TU_test_tsu_queue_ownership := \
	ssd/TSUBase.cpp \
	ssd/NVMPHYONFINVDDR2.cpp \
	ssd/SCAChannelArbiter.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	ssd/Stats.cpp \
	ssd/Flash_Transaction_Queue.cpp \
	ssd/QueueProbe.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlash.cpp \
	nvm_chip/FlashMemory/FlashChip.cpp \
	nvm_chip/FlashMemory/Die.cpp \
	nvm_chip/FlashMemory/Plane.cpp \
	nvm_chip/FlashMemory/Block.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_tsu_priority_fallback drives TSUPriorityOutOfOrder's private read and
# write queue selectors through the public submit/schedule path:
#   TSUPriorityOutOfOrder    the selectors under test
#   TSUBase                  its base, and the dispatch it calls
#   GCAndWLUnitBase          base of the test's GC stub; the selectors ask it
#                            whether GC is in urgent mode before choosing a queue
#   FTL, NVM_Firmware        the scheduler reaches the GC unit through the FTL
#   PreconditioningSelector  constructed by FTL.cpp to choose preconditioned
#                            addresses; undefined symbol without it
#   NVMPHYONFINVDDR2         the controller type TSUBase holds, and the base of
#   NVMPHYONFI, NVMPHYBase   the test's recording stub
#   Stats                    static counters referenced by the controller and FTL
#   Flash_Transaction_Queue  the per-priority queues the selectors scan
#   QueueProbe               their statistics
#   NVMTransactionFlashRD,   the read, write and erase transactions the cases
#   ...WR, ...ER, ...Flash   submit
#   FlashBlockManagerBase,   bookkeeping the FTL stack references
#   AddressMappingUnitBase,
#   DataCacheManagerBase
#   HostInterfaceBase        referenced for transaction statistics
#   PCIeSwitch, PCIeLink,    referenced by HostInterfaceBase
#   PCIeRootComplex
#   FlashChip, Die, Plane,   the chip model the controller instantiates
#   Block, PhysicalPageAddress, FlashParameterSet
#   Engine, EventTree        the simulator clock read during construction
#   XMLWriter, LogicalAddressPartitioningUnit, RandomGenerator,
#   CMRRandomGenerator, HelperFunctions, StringTools   supporting utilities
TU_test_tsu_priority_fallback := \
	ssd/TSUPriorityOutOfOrder.cpp \
	ssd/TSUBase.cpp \
	ssd/GCAndWLUnitBase.cpp \
	ssd/FTL.cpp \
	ssd/NVM_Firmware.cpp \
	ssd/PreconditioningSelector.cpp \
	ssd/NVMPHYONFINVDDR2.cpp \
	ssd/SCAChannelArbiter.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	ssd/Stats.cpp \
	ssd/Flash_Transaction_Queue.cpp \
	ssd/QueueProbe.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashER.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/FlashBlockManagerBase.cpp \
	ssd/AddressMappingUnitBase.cpp \
	ssd/DataCacheManagerBase.cpp \
	ssd/HostInterfaceBase.cpp \
	communication/PCIeSwitch.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	nvm_chip/FlashMemory/FlashChip.cpp \
	nvm_chip/FlashMemory/Die.cpp \
	nvm_chip/FlashMemory/Plane.cpp \
	nvm_chip/FlashMemory/Block.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp \
	nvm_chip/FlashMemory/FlashParameterSet.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp \
	utils/RandomGenerator.cpp \
	utils/CMRRandomGenerator.cpp \
	utils/HelperFunctions.cpp \
	utils/StringTools.cpp

# test_write_completion_stale_timer drives HostInterfaceNVMe's write-completion
# coalescing timer through its public interface and the real event engine:
#   HostInterfaceNVMe        the coalescing and timer-dispatch code under test
#   HostInterfaceBase        its base, and the completion-delivery entry points
#                            the test overrides
#   UserRequest              the requests being completed
#   DataCacheManagerBase     referenced by the host interface
#   NVMTransactionFlashRD,   request segmentation references the transaction
#   ...WR, ...ER, ...Flash   hierarchy
#   ZoneManager, ZNSConfig,  the optional ZNS observer the host interface can
#   FlashBlockManagerZNS,    forward to, and the block bookkeeping it reaches
#   FlashBlockManagerBase,
#   AddressMappingUnitBase,
#   GCAndWLUnitBase, Stats
#   NVMPHYONFI, NVMPHYBase   referenced by the block manager
#   HostParameterSet,        parameter sets referenced by the ZNS path
#   IOFlowParameterSet,
#   StreamParameterSet
#   PCIeSwitch, PCIeLink,    the PCIe node the host interface derives from
#   PCIeRootComplex
#   PhysicalPageAddress      addressing used by the transaction hierarchy
#   Engine, EventTree        the real event queue that registers and dispatches
#                            the coalescing timers
#   XMLWriter, LogicalAddressPartitioningUnit, RandomGenerator,
#   CMRRandomGenerator, HelperFunctions, StringTools   supporting utilities
TU_test_write_completion_stale_timer := \
	ssd/HostInterfaceNVMe.cpp \
	ssd/HostInterfaceBase.cpp \
	ssd/UserRequest.cpp \
	ssd/DataCacheManagerBase.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashER.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/ZoneManager.cpp \
	ssd/ZNSConfig.cpp \
	ssd/FlashBlockManagerZNS.cpp \
	ssd/FlashBlockManagerBase.cpp \
	ssd/AddressMappingUnitBase.cpp \
	ssd/GCAndWLUnitBase.cpp \
	ssd/Stats.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	host/HostParameterSet.cpp \
	host/IOFlows/IOFlowParameterSet.cpp \
	storage_subsystem/StreamParameterSet.cpp \
	communication/PCIeSwitch.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp \
	utils/RandomGenerator.cpp \
	utils/CMRRandomGenerator.cpp \
	utils/HelperFunctions.cpp \
	utils/StringTools.cpp

# test_queue_probe_contract needs only the queue, the probe, the transactions
# they account for, and the simulator clock and reporting those two depend on.
# test_nvm_transaction_transfer_accumulator constructs real read and write
# transactions to observe their constructor-initialised accumulators, so it needs
# the two transaction translation units and the engine the base constructor's
# issueTime(Simulator->Time()) reaches.
# test_q08_execution_time_sentinel links the real host-interface statistics
# consumer plus the transaction types it reads and the engine that supplies
# simulated time.
TU_test_q08_execution_time_sentinel := \
	ssd/HostInterfaceBase.cpp \
	communication/PCIeSwitch.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/UserRequest.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

TU_test_nvm_transaction_transfer_accumulator := \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlash.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_onfi_timing_profiles exercises the ONFI 5.0/6.0 timing-mode table and
# profile builder in isolation: pure functions over ONFIConventionalTimingProfile
# and ONFITimingOverrides, no simulator object, no channel, no PHY.
TU_test_onfi_timing_profiles := \
	ssd/ONFITimingProfiles.cpp \
	ssd/ONFIConventionalTimingProfile.cpp \
	ssd/SCATimingProfile.cpp

# test_device_parameter_onfi_config drives the real DeviceParameterSet parser
# and serializer for the public ONFI configuration contract (M1.2c): the same
# closure test_device_parameter_key_roundtrip uses, since both exercise
# DeviceParameterSet's (de)serialization in isolation.
TU_test_device_parameter_onfi_config = $(TU_test_device_parameter_key_roundtrip)

# test_sca_channel_arbiter exercises SCAChannelArbiter in isolation: no
# simulator object, no channel, no PHY, no Engine.
TU_test_sca_channel_arbiter := \
	ssd/SCAChannelArbiter.cpp

# HostIORequest.h is a pure header (struct/class definitions only, no
# corresponding .cpp) -- this test needs no production translation unit at
# all beyond its own source file.
TU_test_hostio_request_placement_default :=

TU_test_queue_probe_contract := \
	ssd/Flash_Transaction_Queue.cpp \
	ssd/QueueProbe.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlash.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_backend_write_dma_association drives DeviceManagerBackendQueuePair:
#   DeviceManager            the queue pair under test
#   UserRequest              the requests whose buffers the test attributes
#   PCIeLink, PCIeRootComplex, PCIeSwitch   the transport the queue pair rings
#                            its submission doorbell through
#   Engine, EventTree        the real event queue the link registers on
#   LogicalAddressPartitioningUnit  referenced by Engine::Reset
# test_host_completion_queue_identity drives RequestFetchUnitNVMe::
# SendCompletionQueueElement and PCIeRootComplex::ConsumePcieMessage, so it needs
# the same closure as the other host-interface tests plus the PCIe transport.
TU_test_host_completion_queue_identity = $(TU_test_pcie_read_completion_identity)

# test_host_stream_manager_ownership constructs the NVMe and the SATA host
# interfaces as well as its own bare subclass, so it needs the SATA interface on
# top of the NVMe closure that test already names.
TU_test_host_stream_manager_ownership = \
	ssd/HostInterfaceSATA.cpp \
	$(TU_test_pcie_read_completion_identity)

# test_sata_ncq_capacity drives a real HostInterfaceSATA over a real PCIe rig,
# so it needs the identical closure.
TU_test_sata_ncq_capacity = $(TU_test_host_stream_manager_ownership)

# A5.6 Phase 6 closure: drives real HostInterfaceNVMe AND HostInterfaceSATA
# rigs in one binary, so it needs both interfaces' closures.
TU_test_physical_command_pending_snapshot = $(TU_test_host_stream_manager_ownership)

# test_nvme_queue_capacity drives IOFlowBase's real NVMe admission/completion
# path on a bare subclass -- the same closure test_host_request_splitting needs.
TU_test_nvme_queue_capacity = $(TU_test_kv_session_flow)

# test_nvme_pending_fetch_backlog drives a real HostInterfaceNVMe/
# InputStreamManagerNVMe over a real PCIe rig (device-side fetch backlog
# accounting), so it needs the same closure test_pcie_read_completion_identity
# needs -- HostInterfaceNVMe.cpp plus its own transaction/FTL/communication/
# sim/utils dependencies.
TU_test_nvme_pending_fetch_backlog = $(TU_test_pcie_read_completion_identity)

# test_flow_parameter_parsing needs only the parameter set it parses and the
# reporting helpers that parameter set is compiled against.
TU_test_flow_parameter_parsing := \
	host/IOFlows/IOFlowParameterSet.cpp \
	storage_subsystem/StreamParameterSet.cpp \
	utils/XMLWriter.cpp

# test_synthetic_inter_arrival_time drives the static
# IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec, which lives in
# the same translation unit as the parser above, so it needs the same closure.
TU_test_synthetic_inter_arrival_time = $(TU_test_flow_parameter_parsing)

# test_moe_random_placement_seed drives IOFlowParameterSetMoe::DeserializeFromXml (the
# P2.0 Fix 1 parser changes) the same way test_flow_parameter_parsing drives Synthetic's,
# plus the real placement builder, ExpertPlacement::Build (kvgen/moe/moe_placement.cpp),
# to verify actual expert placements rather than any aggregate. fs_model.cpp is needed
# only because moe_placement.cpp's ext4 branch references Ext4Allocator's methods, which
# are not inline -- this test never takes that branch, but the symbols must still resolve
# at link time.
TU_test_moe_random_placement_seed := \
	host/IOFlows/IOFlowParameterSetMoe.cpp \
	host/IOFlows/IOFlowParameterSet.cpp \
	storage_subsystem/StreamParameterSet.cpp \
	utils/XMLWriter.cpp \
	kvgen/moe/moe_placement.cpp \
	kvgen/fs_model.cpp

# test_plane_allocation_groups builds the multi-stream block manager, which pulls
# in the transactions, statistics and simulator clock its construction touches.
# test_erase_histogram_ownership constructs two FTLs and one block manager, so it
# needs the same closure as the FTL test plus the multi-stream block manager.
TU_test_erase_histogram_ownership = $(TU_test_ftl_preconditioning_seed)

# test_two_live_ftls names only FTL's constructor and destructor, so it needs
# the FTL closure and nothing more.  It compiles against the pre-fix source too,
# which is the point of it.
TU_test_two_live_ftls = $(TU_test_ftl_preconditioning_seed)

# test_device_stats_ownership constructs FTLs and drives FTL::ReportResultsInXML,
# so it needs the FTL closure - which already carries XMLWriter - and nothing
# more.  Recursively expanded, because that closure is defined below.
TU_test_device_stats_ownership = $(TU_test_ftl_preconditioning_seed)

# test_q05_zero_execution_page_movement_average drives the same report on the same
# kind of FTL, so it needs the same closure.
TU_test_q05_zero_execution_page_movement_average = $(TU_test_ftl_preconditioning_seed)

# test_block_pool_page_vector builds block managers of two different geometries
# and drives InvalidatePage, AddErasedBlockToPool and IsPageValid, so it needs
# the block-manager closure and nothing beyond it.  Recursively expanded,
# because that closure is defined below.
TU_test_block_pool_page_vector = $(TU_test_plane_allocation_groups)

# test_address_mapping_geometry builds AddressMappingUnitPageLevel instances of
# two geometries, so it needs the page-level mapping unit and its base on top of
# the block-manager closure those pull in.  Recursively expanded, because that
# closure is defined below.
TU_test_address_mapping_geometry = \
	ssd/AddressMappingUnitPageLevel.cpp \
	$(TU_test_plane_allocation_groups)

# test_cache_mode_ownership drives a real DataCacheManagerFlashSimple through the
# user-request-arrived handler and the PHY's transaction-serviced signal, so it
# needs the simple cache manager and the cache itself on top of the closure the
# callback-isolation test already names for a host interface, a PHY and the base
# cache manager.
TU_test_cache_mode_ownership = \
	ssd/DataCacheManagerFlashSimple.cpp \
	ssd/DataCacheFlash.cpp \
	$(TU_test_component_callback_isolation)

# test_kv_session_flow checks the prefix addressing contract of IOFlowKVSession,
# and test_address_layout_seed drives the same flow, so they link the same set.
TU_test_kv_session_flow := \
	host/IOFlows/IOFlowKVSession.cpp \
	host/IOFlows/IOFlowBase.cpp \
	host/SATAHBA.cpp \
	communication/PCIeRootComplex.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeSwitch.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp
# test_completion_identifier_validation drives IOFlowBase::nvmeConsumeIoRequest on
# a bare subclass, so it needs the same closure IOFlowBase itself needs.
TU_test_completion_identifier_validation = $(TU_test_kv_session_flow)

# test_host_request_splitting drives IOFlowBase::SplitExtents and the real
# completion funnel on a bare subclass, so it needs the same closure.
TU_test_host_request_splitting = $(TU_test_kv_session_flow)

# test_sata_hba_integration drives a real SATAHBA and a bare IOFlowBase
# subclass through the SATA completion path, so it needs the same closure
# IOFlowKVSession's SATA test does -- which already carries PCIeSwitch.cpp.
TU_test_sata_hba_integration = $(TU_test_kv_session_flow)

# test_n07_equal_arrival_time_requests drives the same production entry point on
# the same real IOFlowBase, so it needs the same closure.
TU_test_n07_equal_arrival_time_requests = $(TU_test_completion_identifier_validation)

# test_n05_short_term_average_guard drives the same real IOFlowBase through the
# same completion entry point, then reads its periodic averages.
TU_test_n05_short_term_average_guard = $(TU_test_completion_identifier_validation)

# test_jbof_stripe_mapping drives SplitFTLComponents::JbofStripe, which is a pure
# function of (host LBA, blocks-per-page, backend count) and depends on nothing
# else in the simulator.
TU_test_jbof_stripe_mapping = split_ftl/DpuPageSplitter.cpp

# test_dpu_stripe_unit_mapping drives the same pure splitter with a stripe unit
# of P pages (DPUParameterSet::Stripe_Unit_Sectors), plus the header-only
# StripePlacementPolicy that answers Resolve() with that arithmetic.  The
# four-argument SsdIdFor/BackendLbaFor it calls do not exist at the historical
# baseline, so it lives in the current-only lane.
TU_test_dpu_stripe_unit_mapping = split_ftl/DpuPageSplitter.cpp

# test_dpu_jbof_ownership_lifecycle builds and tears down a real
# DPU/JBOF subsystem through StorageSubsystemBuilder::BuildStorageSubsystem,
# so it needs the same whole-tree closure test_builder_gcwl_binding does.
TU_test_dpu_jbof_ownership_lifecycle = $(TU_test_builder_gcwl_binding)

# test_gc_wl_erase_bookkeeping drives FlashBlockManagerMultiStream's GC/WL
# marking primitives directly, so it needs the multi-stream manager and the
# plane bookkeeping closure the allocation-groups test already names.
TU_test_gc_wl_erase_bookkeeping = $(TU_test_plane_allocation_groups)

# test_static_wl_erase_spread poses plane erase counts on the real block manager
# and drives the real GCAndWLUnitBase static-WL trigger over them, so it needs
# the same closure as the other block-manager tests.
# This test constructs a whole storage subsystem through the real builder, which
# reaches the host interfaces, the caches, the PCIe/SplitFTL graph and the flash
# model -- effectively every production translation unit but the entry point.
# Enumerated rather than hand-listed because a 98-entry literal list would rot;
# sorted so the link order is deterministic.  The names are relative to a source
# root, so the differential target can re-prefix them with the baseline root and
# its missing-file accounting still applies.
# Only the configuration layer: the parser, the flash parameter set it nests, and
# the writer the serializer emits through.  Nothing of the simulator is needed.
# The FDP manager, the base it shares with its siblings, the GC/WL unit the seal
# calls into when it takes a replacement frontier, and the transactions.  No
# mapping unit, no TSU, no engine run.
# The mapping unit, the block manager it allocates through, and the GC/WL unit the
# manager calls on frontier rollover.  No TSU, no engine run.
TU_test_translation_page_range_contract = $(TU_test_overfull_drain_gc_barrier)

# test_mapping_writeback_placement_identity drives the real
# AddressMappingUnitPageLevel writeback generator into the real
# FlashBlockManagerFDP translation allocator, through a real FTL and a TSU whose
# pure virtuals are inert, so it needs the barrier closure plus the FDP manager.
# test_overfull_write_cmt_readmission drives the real overfull-plane drain through
# the real queryCmt, CMT and MultiStream block manager, with a real FTL and a TSU
# that records what was submitted.  The barrier closure already carries every one
# of those (it includes the plane-allocation closure, which names the block
# managers), so it needs nothing beyond it.  -fno-access-control lets the test
# observe the private deferred queues without adding production getters (the N-46
# mechanism).
TU_test_overfull_write_cmt_readmission = $(TU_test_overfull_drain_gc_barrier)

EXTRA_test_overfull_write_cmt_readmission := -fno-access-control

# test_n62_waiting_reservation_pin drives the real CachedMappingTable eviction
# policy and the real slot-pressure stall through the real queryCmt, with a real
# FTL, block manager and a TSU that records what was submitted -- the same closure
# the overfull-drain tests use.  -fno-access-control lets it observe the private
# CMT and the private deferred queues without adding production getters.
TU_test_n62_waiting_reservation_pin = $(TU_test_overfull_drain_gc_barrier)

# test_n63_gc_relocation_with_reservation drives the real GC relocation path into
# the real CMT and mapping-arrival handler, so it needs the same closure.
TU_test_n63_gc_relocation_with_reservation = $(TU_test_overfull_drain_gc_barrier)

# test_n61_free_block_credits drives the real synthetic-read gate, the real GC
# admission test and the real capacity drain, so it needs the page-level GC unit
# on top of the shared closure.
TU_test_n61_free_block_credits = $(TU_test_overfull_drain_gc_barrier) \
	ssd/GCAndWLUnitPageLevel.cpp

EXTRA_test_n61_free_block_credits := -fno-access-control

# test_rga_fallback_victim_selection (A5.7 Stage A) drives the real
# GCAndWLUnitPageLevel::CheckGcRequired RGA branch and its fallback, through a
# real AddressMappingUnitPageLevel/FTL/TSUBase, so it needs the identical
# closure test_n61_free_block_credits uses. No -fno-access-control: every
# field and method this test touches is already public or reached through
# existing accessors.
TU_test_rga_fallback_victim_selection = $(TU_test_n61_free_block_credits)

# test_random_p_victim_eligibility drives the real
# GCAndWLUnitPageLevel::CheckGcRequired RANDOM_P branch through the identical
# real AddressMappingUnitPageLevel/FTL/TSUBase harness
# test_rga_fallback_victim_selection uses, so it needs the same closure.
TU_test_random_p_victim_eligibility = $(TU_test_n61_free_block_credits)

# test_gc_retry_exhaustion_safety drives the real
# GCAndWLUnitPageLevel::CheckGcRequired RANDOM/RANDOM_P/RANDOM_PP retry-
# exhaustion paths through the identical real
# AddressMappingUnitPageLevel/FTL/TSUBase harness the other victim-selection
# tests use, so it needs the same closure.
TU_test_gc_retry_exhaustion_safety = $(TU_test_n61_free_block_credits)

# test_rga_bounded_victim_sample drives the real GCAndWLUnitPageLevel::CheckGcRequired
# RGA branch on planes with fewer samplable blocks than rga_set_size (the "RGA hang"),
# through the same harness, so it needs the same closure. Current-tree only: against
# a tree without the bound its scenarios A-D do not fail, they never return -- the
# test's own alarm(10) turns that into a failure instead of a stuck suite.
TU_test_rga_bounded_victim_sample = $(TU_test_n61_free_block_credits)

# test_fifo_victim_admission_safety drives the real
# GCAndWLUnitPageLevel::CheckGcRequired FIFO branch through the identical
# real AddressMappingUnitPageLevel/FTL/TSUBase harness the other
# victim-selection tests use, so it needs the same closure.
TU_test_fifo_victim_admission_safety = $(TU_test_n61_free_block_credits)

EXTRA_test_n63_gc_relocation_with_reservation := -fno-access-control

EXTRA_test_n62_waiting_reservation_pin := -fno-access-control

TU_test_mapping_writeback_placement_identity = \
	ssd/FlashBlockManagerFDP.cpp \
	$(TU_test_overfull_drain_gc_barrier)

TU_test_fdp_initial_isolation_seal = $(TU_test_plane_allocation_groups) \
	ssd/FlashBlockManagerFDP.cpp

TU_test_device_parameter_key_roundtrip := \
	ssd/DeviceParameterSet.cpp \
	ssd/ONFITimingProfiles.cpp \
	ssd/ONFIConventionalTimingProfile.cpp \
	ssd/SCATimingProfile.cpp \
	nvm_chip/FlashMemory/FlashParameterSet.cpp \
	utils/XMLWriter.cpp

TU_test_builder_gcwl_binding = $(patsubst $(MQSIM_SRC_ROOT)/%,%,$(filter-out $(MQSIM_SRC_ROOT)/main.cpp,$(shell find $(MQSIM_SRC_ROOT) -name '*.cpp' | sort)))

# test_physical_config_provenance_scenario_stability calls
# StorageSubsystemBuilder::BuildStorageSubsystem directly, exactly like
# test_builder_gcwl_binding, so it needs the same whole-tree closure.
TU_test_physical_config_provenance_scenario_stability = $(TU_test_builder_gcwl_binding)

# Needs the full production builder (StorageSubsystemBuilder, same as
# test_builder_gcwl_binding) to construct real, fully-wired multi-stream
# devices -- including a real flash controller, which VerifyPreconditionedState's
# reverse-mapping check calls into.
TU_test_precondition_shared_plane_invariant = $(TU_test_builder_gcwl_binding)
TU_test_zns_global_address_correctness = $(TU_test_builder_gcwl_binding)
TU_test_zns_write_pointer_admission = $(TU_test_builder_gcwl_binding)
TU_test_zns_stripe_group_mapping = $(TU_test_builder_gcwl_binding)
TU_test_zns_read_allocation_defect = $(TU_test_builder_gcwl_binding)
TU_test_zns_deferred_physical_erase = $(TU_test_builder_gcwl_binding)
TU_test_write_staging_capacity_invariants = $(TU_test_builder_gcwl_binding)
TU_test_fdp_multi_producer_placement = $(TU_test_builder_gcwl_binding)
TU_test_fdp_multi_producer_scheduler = $(TU_test_builder_gcwl_binding)
TU_test_fdp_multi_producer_phase_gating = $(TU_test_builder_gcwl_binding)
TU_test_fdp_multi_producer_provenance = $(TU_test_builder_gcwl_binding)
TU_test_fdp_multi_producer_placement_configs = $(TU_test_builder_gcwl_binding)
TU_test_trace_based_fdp_placement_propagation = $(TU_test_builder_gcwl_binding)

# test_phase_barrier_unresolved_deadlock drives MQSimEngine::Engine directly
# (RegisterSimEvent/StartSimulation/RegisterPhaseBarrierObserver) with no
# device at all -- just the simulator core plus the one utility Engine::Reset
# itself calls.
TU_test_phase_barrier_unresolved_deadlock := \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_engine_initialization_order drives MQSimEngine::Engine's own
# AddObject/RemoveObject/StartSimulation directly, through real SimObject
# subclasses -- the same simulator-core translation units as
# test_phase_barrier_unresolved_deadlock, no device.
TU_test_engine_initialization_order := \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_pslc_wordline_identity drives TSUBase::makeWordlineKey directly
# (protected, exposed via a thin test-only wrapper), so it needs the same
# closure test_tsu_queue_ownership already names.
TU_test_pslc_wordline_identity = $(TU_test_tsu_queue_ownership)

# test_oneshot_expiration_deadline_match drives
# TSUBase::handleOneShotExpirationEvent directly, so it needs the same
# closure test_tsu_queue_ownership already names.
TU_test_oneshot_expiration_deadline_match = $(TU_test_tsu_queue_ownership)

# test_rng_half_open_boundary drives Utils::ClampToHalfOpenUnitInterval and
# Utils::CMRRandomGenerator::NextDouble directly; no device, no simulator
# core.
TU_test_rng_half_open_boundary := \
	utils/CMRRandomGenerator.cpp

TU_test_static_wl_erase_spread = $(TU_test_plane_allocation_groups)

# test_static_wl_victim_eligibility poses plane state on the real block manager and
# drives the real GCAndWLUnitBase static-WL entry point over it, reading back only
# the bookkeeping those two maintain -- the same closure as its sibling.
TU_test_static_wl_victim_eligibility = $(TU_test_plane_allocation_groups)

# test_nvme_queue_addressing exercises only the header-only encode/decode in
# Host_Interface_Defs.h and CommunicationDefinitions.h, so it needs no production
# translation unit at all.
TU_test_nvme_queue_addressing =

# test_pslc_capacity_model exercises only the header-only, pure functions in
# PslcCapacityModel.h (which itself depends on nothing but FlashTypes.h), so it
# needs no production translation unit at all.
TU_test_pslc_capacity_model =

# test_pslc_block_mode_technology drives FlashBlockManagerMultiStream and
# FlashBlockManagerFDP directly, the same closure test_plane_allocation_groups
# already needs for FlashBlockManagerMultiStream, plus FlashBlockManagerFDP's
# own translation unit for the second half of the test.
TU_test_pslc_block_mode_technology = \
	$(TU_test_plane_allocation_groups) \
	ssd/FlashBlockManagerFDP.cpp

# test_pslc_physical_operations (M2.3 Checkpoint 2, Step 6) drives a real
# TSUPriorityOutOfOrder/FTL/GCAndWLUnitBase/NVMPHYONFINVDDR2/FlashChip rig,
# identical in closure to test_tsu_prepared_oneshot_hold's own Rig, plus a
# pure FlashChip/FlashBlockManagerMultiStream section needing nothing more.
TU_test_pslc_physical_operations = $(TU_test_tsu_prepared_oneshot_hold)

# test_pslc_live_dispatch (M2.4 Checkpoint 3, Stage F) drives a real,
# entirely unstubbed FlashChip/ONFIChannelNVDDR2/NVMPHYONFINVDDR2 -- the same
# closure test_component_callback_isolation already needs for a real PHY, a
# safe superset (TSUBase/HostInterfaceBase/DataCacheManagerBase/UserRequest
# are unused by this test but harmless to link).
TU_test_pslc_live_dispatch = $(TU_test_component_callback_isolation)

# test_pslc_foldback_migration (M2.5 Checkpoint 4) drives the FULL real
# production stack -- real PHY/channel/chip (as test_pslc_live_dispatch
# needs), real TSU, and real AddressMappingUnitPageLevel/
# FlashBlockManagerMultiStream/GCAndWLUnitPageLevel (as test_overfull_drain_
# gc_barrier's own TU_test_plane_allocation_groups needs, but with a real TSU
# in place of that test's stub) -- so it needs the union of both closures
# plus the two PageLevel translation units neither pulls in on its own.
TU_test_pslc_foldback_migration = \
	$(TU_test_tsu_priority_fallback) \
	ssd/FlashBlockManagerMultiStream.cpp \
	ssd/AddressMappingUnitPageLevel.cpp \
	ssd/GCAndWLUnitPageLevel.cpp \
	ssd/ONFIChannelBase.cpp \
	ssd/ONFIChannelNVDDR2.cpp \
	ssd/ONFIConventionalTimingProfile.cpp

# test_n03_wl_page_movement_count needs the identical real-stack
# closure test_pslc_foldback_migration does -- same component list, static
# wear-levelling instead of pSLC fold-back.
TU_test_n03_wl_page_movement_count = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_concurrency (M2.5 Checkpoint 4, Stage 5) needs the
# identical real-stack closure test_pslc_foldback_migration does.
TU_test_pslc_foldback_concurrency = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_sustained (M2.5 Checkpoint 4, Stage 8) needs the same
# real-stack closure too.
TU_test_pslc_foldback_sustained = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_tlc (M2.5 Checkpoint 4, Stage 10) needs the same
# real-stack closure too.
TU_test_pslc_foldback_tlc = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_nonrevisited (M2.5 Correctness Closure, TASK 1/2) needs
# the same real-stack closure too.
TU_test_pslc_foldback_nonrevisited = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_adversarial (M2.5 Correctness Closure, TASK 3) needs the
# same real-stack closure too.
TU_test_pslc_foldback_adversarial = $(TU_test_pslc_foldback_migration)

# test_pslc_foldback_liveness_sustained (M2.5 Correctness Closure, TASK 4)
# needs the same real-stack closure too.
TU_test_pslc_foldback_liveness_sustained = $(TU_test_pslc_foldback_migration)

# test_fdp_pslc_ownership_invariants (M2.7 Checkpoint E) needs the same
# FDP-variant closure test_fdp_pslc_foldback_migration does.
TU_test_fdp_pslc_ownership_invariants = $(TU_test_fdp_pslc_foldback_migration)

# test_pslc_foldback_completion_trigger (M2.7 Checkpoint E) exercises both
# the MultiStream and the FDP variants of the completion-triggered fold-back
# recheck in one file, so it needs both block managers' TUs.
TU_test_pslc_foldback_completion_trigger = \
	$(TU_test_pslc_foldback_migration) \
	ssd/FlashBlockManagerFDP.cpp

# test_pslc_pool_routing (M2.4 Checkpoint 3, Stage F) drives a real
# AddressMappingUnitPageLevel + FlashBlockManagerMultiStream through the
# actual foreground write-routing decision -- the same closure
# test_overfull_drain_gc_barrier already needs for that pairing.
TU_test_pslc_pool_routing = $(TU_test_overfull_drain_gc_barrier)

# test_fdp_pslc_frontier_shell (M2.7 Checkpoint B) constructs
# FlashBlockManagerFDP directly, the same closure test_fdp_initial_isolation_seal
# already needs for that class.
TU_test_fdp_pslc_frontier_shell = $(TU_test_fdp_initial_isolation_seal)

# test_fdp_pslc_lazy_acquisition (M2.7 Checkpoint C) constructs
# FlashBlockManagerFDP directly and drives AddressMappingUnitPageLevel's own
# routing decision against it -- the same closure as its sibling.
TU_test_fdp_pslc_lazy_acquisition = $(TU_test_fdp_initial_isolation_seal)

# test_fdp_no_hint_placement (Stage B2b no-hint FDP) constructs
# FlashBlockManagerFDP directly, the same closure its FDP-constructing
# siblings above already need.
TU_test_fdp_no_hint_placement = $(TU_test_fdp_initial_isolation_seal)

# test_fdp_pslc_foldback_migration (M2.7 Checkpoint D) drives a REAL
# fold-back episode for FlashBlockManagerFDP through the full, unstubbed
# production stack -- the same closure test_pslc_foldback_migration needs,
# with FlashBlockManagerFDP in place of FlashBlockManagerMultiStream.
TU_test_fdp_pslc_foldback_migration = \
	$(TU_test_tsu_priority_fallback) \
	ssd/FlashBlockManagerFDP.cpp \
	ssd/AddressMappingUnitPageLevel.cpp \
	ssd/GCAndWLUnitPageLevel.cpp \
	ssd/ONFIChannelBase.cpp \
	ssd/ONFIChannelNVDDR2.cpp \
	ssd/ONFIConventionalTimingProfile.cpp

# The two N-54 tests drive the nonexisting-read path: one through both page-level
# block managers, one through the real address mapping unit on top of them, so
# each needs the FDP manager alongside its base closure.
TU_test_nonexisting_read_page_ownership = $(TU_test_plane_allocation_groups) \
	ssd/FlashBlockManagerFDP.cpp

# test_ruh_copy_provenance builds the two FDP block populations through the real
# manager and drives the real DeviceStats attribution over them.  It is NOT an
# N-54 differential -- the attribution is correct on both roots -- so it sits in
# the ordinary linked lane rather than LINKED_DIFFERENTIAL.
TU_test_ruh_copy_provenance = $(TU_test_nonexisting_read_page_ownership)

# test_flash_write_placement_contract constructs NVMTransactionFlashWR directly
# and reads back one member, so it needs only the transaction types themselves.
TU_test_flash_write_placement_contract := \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/UserRequest.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/LogicalAddressPartitioningUnit.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp

TU_test_nonexisting_read_mapping_identity = $(TU_test_translation_directory_bounds) \
	ssd/FlashBlockManagerFDP.cpp

# test_oneshot_seal_page_accounting drives both sealing block managers through
# their own allocation entry points, so it needs the FDP manager on top of the
# plane bookkeeping closure that already carries MultiStream, ZNS and the base.
TU_test_oneshot_seal_erase_conservation = $(TU_test_oneshot_seal_page_accounting)

# test_oneshot_replacement_block_type drives both sealing managers with a real GC
# unit stub behind them, so it needs the FDP manager on top of the plane bookkeeping
# closure (which already carries MultiStream, ZNS and GCAndWLUnitBase).
# test_phy_suspend_bookkeeping drives ChipBookKeepingEntry's own arithmetic, which is
# header-only, so it needs nothing linked beyond what the header pulls in.
TU_test_phy_suspend_bookkeeping =

TU_test_oneshot_replacement_block_type = $(TU_test_oneshot_seal_page_accounting)

# test_translation_directory_bounds drives the real mapping unit with a stub PHY, so it
# needs the same closure the overfull-drain barrier test uses.
TU_test_translation_directory_bounds = $(TU_test_overfull_drain_gc_barrier)

# test_overfull_drain_gc_barrier drives the real AddressMappingUnitPageLevel with a real
# block manager and FTL behind it, plus a stub scheduler, so it needs the mapping unit and
# the FTL on top of the plane bookkeeping closure.
TU_test_overfull_drain_gc_barrier = \
	ssd/AddressMappingUnitPageLevel.cpp \
	ssd/FTL.cpp \
	ssd/NVM_Firmware.cpp \
	ssd/PreconditioningSelector.cpp \
	ssd/TSUBase.cpp \
	utils/HelperFunctions.cpp \
	$(TU_test_plane_allocation_groups)

TU_test_oneshot_seal_page_accounting = \
	ssd/FlashBlockManagerFDP.cpp \
	$(TU_test_plane_allocation_groups)

# test_gc_overfull_resurrection additionally wires a real GCAndWLUnitPageLevel
# (test_overfull_drain_gc_barrier never does, since it does not need GC admission
# for its own narrow purpose), so it needs that concrete class on top of the
# mapping-unit/FTL closure the barrier test already names.
TU_test_gc_overfull_resurrection = \
	ssd/GCAndWLUnitPageLevel.cpp \
	$(TU_test_overfull_drain_gc_barrier)

# test_gc_erase_completion_invariant re-execs itself to contain the guard's
# exit(1), and drives the real GCAndWLUnitBase completion handler, so it needs
# the GC unit's closure on top of the plane bookkeeping one.
TU_test_gc_erase_completion_invariant = $(TU_test_plane_allocation_groups)

# test_tsu_dispatch_reentrancy drives a real TSUPriorityOutOfOrder through a
# controller stub that re-enters the scheduler from inside SendCommandToChip, so
# it needs the same closure the priority-fallback scheduler test names.
TU_test_tsu_dispatch_reentrancy = $(TU_test_tsu_priority_fallback)

# test_tsu_priority_per_channel_release constructs and
# destroys a real TSUPriorityOutOfOrder directly through its public
# constructor/destructor, so it needs the identical closure
# test_tsu_priority_fallback uses.
TU_test_tsu_priority_per_channel_release = $(TU_test_tsu_priority_fallback)

# test_tsu_prepared_oneshot_hold drives the same real scheduler, but also needs a
# real FlashBlockManagerMultiStream: the prepared-bundle hold exists because
# SealOneShotWordline is not repeatable, and the test counts seal calls to prove
# the retry does not seal again.  That is the scheduler closure plus the
# multi-stream block manager and what it in turn pulls in.
TU_test_tsu_prepared_oneshot_hold = \
	$(TU_test_tsu_priority_fallback) \
	ssd/FlashBlockManagerMultiStream.cpp \
	ssd/FlashBlockManagerZNS.cpp \
	ssd/ZNSConfig.cpp

# test_tsu_oneshot_seal_ownership needs exactly the same closure: a real
# scheduler plus a real FlashBlockManagerMultiStream whose SealOneShotWordline
# it re-enters through.
TU_test_tsu_oneshot_seal_ownership = $(TU_test_tsu_prepared_oneshot_hold)

# test_steady_state_solver drives Utils::Euler_estimation and
# Utils::BinomialProbability directly, so it needs only the helper translation
# unit they both live in.
TU_test_steady_state_solver = utils/HelperFunctions.cpp

# test_random_gc_steady_state_distribution drives
# Utils::ComputeRandomGcSteadyStateDistribution and
# Utils::ValidateRandomGcSteadyStateDistribution directly, so it
# needs only the same helper translation unit.
TU_test_random_gc_steady_state_distribution = utils/HelperFunctions.cpp

# test_preconditioning_selector drives SSD_Components::PreconditioningSelector,
# a pure function of (capacity, count, strategy, seed) with no other dependency.
TU_test_preconditioning_selector = ssd/PreconditioningSelector.cpp
TU_test_address_layout_seed = $(TU_test_kv_session_flow)
TU_test_kv_prefix_exhaustion = $(TU_test_kv_session_flow)

# test_random_generator_seed needs only the generator and the engine behind it.
TU_test_random_generator_seed := \
	utils/RandomGenerator.cpp \
	utils/CMRRandomGenerator.cpp

# Translation units that did not exist at the differential baseline revision.
#
# The TU_ lists describe the CURRENT dependency closure, and the differential
# harness reuses them against MQSIM_BASELINE_SRC_ROOT.  That works only while
# both revisions need the same sources.  When a stage adds a production source
# -- Stage 6B.11 added ssd/PreconditioningSelector.cpp, which current FTL.cpp
# constructs and the baseline FTL.cpp knows nothing about -- the baseline root
# has no such file and the baseline link fails on "no such file", which the
# harness correctly reports as "not a valid differential".  Demoting the tests
# to LINKED_CURRENT_ONLY would throw away four real differentials to dodge a
# build-list problem.
#
# Naming the file here instead says which revision it belongs to: the baseline
# closure omits it, the current closure keeps it, and each side compiles the
# sources its own revision actually needs.
#
# This is deliberately an explicit list rather than a wildcard over whatever
# happens to be present.  A wildcard cannot tell "this source did not exist and
# was not required in this revision" from "a required source is unexpectedly
# missing", and would silently turn the second into a passing build.  A TU
# absent from the baseline root and absent from this list is still a hard
# failure.
TU_INTRODUCED_AFTER_BASELINE := ssd/PreconditioningSelector.cpp

# test_ftl_preconditioning_seed constructs an FTL, so it needs the FTL itself,
# the firmware base it derives from, and everything the constructor and
# destructor touch - the erase histogram and the RandomGenerator the FTL owns
# by value.  The remainder is the closure FTL.cpp itself references.
# PreconditioningSelector is part of that closure: FTL.cpp constructs one to
# choose the preconditioned addresses, so the symbol is undefined without it.
# Recursively expanded, because the closure it extends is defined below.
TU_test_ftl_preconditioning_seed = \
	ssd/FTL.cpp \
	ssd/NVM_Firmware.cpp \
	ssd/PreconditioningSelector.cpp \
	utils/HelperFunctions.cpp \
	$(TU_test_plane_allocation_groups)

# test_background_occupancy_contract calls FTL::ComputeBackgroundOccupancyPercent
# directly, a static method -- the same closure test_ftl_preconditioning_seed
# needs to link FTL.cpp at all.
TU_test_background_occupancy_contract = $(TU_test_ftl_preconditioning_seed)

TU_test_plane_allocation_groups := \
	ssd/FlashBlockManagerMultiStream.cpp \
	ssd/FlashBlockManagerZNS.cpp \
	ssd/FlashBlockManagerBase.cpp \
	ssd/GCAndWLUnitBase.cpp \
	ssd/Stats.cpp \
	ssd/ZNSConfig.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashER.cpp \
	ssd/NVMTransactionFlash.cpp \
	utils/RandomGenerator.cpp \
	utils/CMRRandomGenerator.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	ssd/AddressMappingUnitBase.cpp \
	ssd/Flash_Transaction_Queue.cpp \
	ssd/QueueProbe.cpp

# test_component_callback_isolation keeps two controller/scheduler pairs and two
# host-interface/cache-manager pairs alive at once, so it needs the scheduler, the
# controller and the chip model they are built on, the host interface and the cache
# manager, and the simulator clock those constructors read.
TU_test_component_callback_isolation := \
	ssd/TSUBase.cpp \
	ssd/NVMPHYONFINVDDR2.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	ssd/HostInterfaceBase.cpp \
	ssd/DataCacheManagerBase.cpp \
	ssd/UserRequest.cpp \
	ssd/Stats.cpp \
	ssd/Flash_Transaction_Queue.cpp \
	ssd/QueueProbe.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashER.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/ONFIChannelBase.cpp \
	ssd/ONFIChannelNVDDR2.cpp \
	ssd/ONFIConventionalTimingProfile.cpp \
	ssd/SCAChannelArbiter.cpp \
	nvm_chip/FlashMemory/FlashChip.cpp \
	nvm_chip/FlashMemory/Die.cpp \
	nvm_chip/FlashMemory/Plane.cpp \
	nvm_chip/FlashMemory/Block.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp \
	communication/PCIeSwitch.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp

# test_pcie_read_completion_identity drives PCIeRootComplex::ConsumePcieMessage
# and HostInterfaceNVMe's fetch unit, so it needs the same closure as the
# write-completion test plus the PCIe transport.
TU_test_pcie_read_completion_identity := \
	ssd/HostInterfaceNVMe.cpp \
	ssd/HostInterfaceBase.cpp \
	ssd/UserRequest.cpp \
	ssd/DataCacheManagerBase.cpp \
	ssd/NVMTransactionFlashRD.cpp \
	ssd/NVMTransactionFlashWR.cpp \
	ssd/NVMTransactionFlashER.cpp \
	ssd/NVMTransactionFlash.cpp \
	ssd/ZoneManager.cpp \
	ssd/ZNSConfig.cpp \
	ssd/FlashBlockManagerZNS.cpp \
	ssd/FlashBlockManagerBase.cpp \
	ssd/AddressMappingUnitBase.cpp \
	ssd/GCAndWLUnitBase.cpp \
	ssd/Stats.cpp \
	ssd/NVMPHYONFI.cpp \
	ssd/NVMPHYBase.cpp \
	host/HostParameterSet.cpp \
	host/IOFlows/IOFlowParameterSet.cpp \
	storage_subsystem/StreamParameterSet.cpp \
	communication/PCIeSwitch.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	nvm_chip/FlashMemory/PhysicalPageAddress.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/XMLWriter.cpp \
	utils/LogicalAddressPartitioningUnit.cpp \
	utils/RandomGenerator.cpp \
	utils/CMRRandomGenerator.cpp \
	utils/HelperFunctions.cpp \
	utils/StringTools.cpp

TU_test_backend_write_dma_association := \
	split_ftl/DeviceManager.cpp \
	ssd/UserRequest.cpp \
	communication/PCIeLink.cpp \
	communication/PCIeRootComplex.cpp \
	communication/PCIeSwitch.cpp \
	sim/Engine.cpp \
	sim/EventTree.cpp \
	utils/LogicalAddressPartitioningUnit.cpp


# ============================================================================
# Reusable, incrementally-cached production-object compilation.
#
# ROOT CAUSE.  check-linked's shell loop (further below) performs one
# `g++ ... test.cpp $(TU_test) -o bin` invocation PER TEST, compiling
# every one of that test's own production translation units FROM SOURCE
# every time -- with 113 LINKED tests sharing a combined set of
# production TUs (one test, test_builder_gcwl_binding, needs nearly the
# entire source tree), the same file is compiled dozens of times over in
# one `make check` run. This is the dominant cost behind the 1665-1811s
# check-linked has measured -- the
# individual tests' own RUNTIME is sub-second; almost all of that time is
# this redundant compilation.
#
# THE FIX, architecturally: compile each shared production TU exactly ONCE
# per build configuration, into a persistent (not mktemp-disposed) cache
# under $(UNIT_BUILD), with GNU Make's own -MMD/-MP dependency tracking
# (this Makefile had none before this stage -- every rebuild recompiled
# blindly, there was nothing TO rebuild incrementally since nothing
# persisted). Direct object-file linking is used, not a static library:
# MQSim has no self-registering-via-static-initializer pattern (confirmed
# by inspection -- Engine is a conventional lazy singleton; nothing
# populates a global registry from a file-scope static constructor with no
# other caller), so there is no risk of `ar`/the linker silently PRUNING an
# archive member that only matters for its own static-init side effect;
# direct .o linking (exactly like the existing shell loop already does)
# always includes every named object regardless of whether anything else
# references it, which is the simpler, strictly safer choice here.
#
# -fno-access-control UNIFORMLY, not per-test, for the SHARED cache only.
# ~18 EXTRA_<test> declarations exist and every single one of them is
# exactly this one flag (confirmed: `grep "^EXTRA_test_" tests/unit/Makefile
# | sort -u` returns exactly one distinct value). It is a pure compile-time
# ACCESS CHECK gate -- it changes whether certain SOURCE compiles, never
# the generated code, symbol names, or layout for code that does not need
# the relaxed check. PRODUCTION .cpp files never access another class's
# private/protected members from outside it (only the TEST .cpp files that
# declare EXTRA_<test> do that), so compiling a production TU with this
# flag always produces IDENTICAL object code to compiling it without -- it
# is provably safe to apply unconditionally to the shared cache, and doing
# so means one cached object serves every test regardless of which ones
# individually declare the flag. EXTRA_<test> is still applied exactly as
# before to each TEST's OWN .cpp compile (the one place it can actually
# matter), preserving "test-specific compilation definitions" precisely
# where that phrase means something.
#
# check-compile-only (6 tests, -fsyntax-only, no object ever produced) and
# differential (a separate, rare, manually-invoked baseline-comparison
# tool, already using its own disposable per-invocation build directory,
# and already recursing into `check` first -- which now benefits from this
# cache too, for free) are UNCHANGED by this stage -- neither has the
# redundant-compilation problem this stage exists to fix, and rewriting
# either would be unrelated scope expansion.
# ============================================================================

# A bare `make -C tests/unit` with no
# explicit target (exactly what tests/build/run_tests.py's run_unit_suite()
# calls, and so what `make test-unit` ultimately runs) was found to do
# NOTHING but report ".build/ is up to date" and exit 0 -- GNU Make's
# default goal is the first target TEXTUALLY defined in the file, and this
# section's own $(UNIT_OBJ_DIRS): mkdir rule (inserted ahead of
# the pre-existing "all: check" target) had silently become that target.
# This was a real, previously-unnoticed regression, caught here only
# because testing exercised the bare, no-target invocation
# run_tests.py actually uses, not just explicit targets --
# fixed by pinning the default goal explicitly, rather than by reordering
# this section (which would reintroduce exactly the same hazard the next
# time a rule is added above "all:").
.DEFAULT_GOAL := all

# Plain ".build", not "$(TEST_DIR).build": the latter evaluates to the
# ambiguous "./.build" (confirmed via `make -p`), which produced
# inconsistent ./-prefixed vs bare path text across different parts of
# Make's internal rule database and caused spurious "No rule to make
# target" errors. This Makefile always runs with cwd already inside
# tests/unit/, so no $(TEST_DIR) prefix is needed here.
UNIT_BUILD := .build

# Guards against scenario H (failed/interrupted builds must never leave
# an incomplete object/binary that a later run treats as valid): without
# this, a recipe killed mid-write (e.g. Ctrl-C, OOM kill) can leave a
# truncated file with a fresh mtime that Make considers up to date.
.DELETE_ON_ERROR:

# Every production TU any LINKED test needs, deduplicated. $(TU_$(t))
# reuses the EXISTING per-test variables verbatim (including
# TU_test_builder_gcwl_binding's own $(shell find ...) -- Make expands it
# like any other variable here, no special-casing needed), so none of the
# ~1100 lines defining them above this block needed to change.
ALL_PRODUCTION_TUS  := $(sort $(foreach t,$(LINKED),$(TU_$(t))))
ALL_PRODUCTION_OBJS := $(addprefix $(UNIT_BUILD)/,$(ALL_PRODUCTION_TUS:.cpp=.o))
UNIT_TEST_OBJ_DIR   := $(UNIT_BUILD)/testobjs
UNIT_TEST_BIN_DIR   := $(UNIT_BUILD)/bin
UNIT_OBJ_DIRS       := $(sort $(dir $(ALL_PRODUCTION_OBJS)) $(UNIT_TEST_OBJ_DIR)/ $(UNIT_TEST_BIN_DIR)/)

UNIT_COMMON_FLAGS := $(CXXSTD) $(CXXWARN) -fno-access-control
UNIT_DEPFLAGS     := -MMD -MP

$(UNIT_OBJ_DIRS):
	@mkdir -p $@

# One EXPLICIT (non-pattern) rule per production TU, generated via
# $(eval $(call ...)) -- not a pattern rule. Two pattern-rule designs were
# tried first and both failed, reproducibly, for prerequisite-driven
# lookups specifically (as opposed to a target given directly on the
# `make` command line, which is a different lookup path and worked for
# both): a single rule with a multi-level stem
# ("$(UNIT_BUILD)/%.o: $(MQSIM_SRC_ROOT)/%.cpp"), and one pattern rule per
# module subdirectory (mirroring the top-level Makefile's own structure).
# `make -d` traced the cause to GNU Make's own BUILT-IN "%.o: %.cpp"
# implicit rule competing during prerequisite resolution; cancelling that
# built-in (a rule with no recipe, the documented way to do so) fixed the
# per-directory version for every NESTED file but not for root-level ones
# (e.g. ExecutionParameterSet.cpp, where $(dir ...) is "./", which does
# not textually match a target with no "./" embedded in it at all) -- and
# even with both fixes layered together, lookups through the fully
# generated ~113-test graph still intermittently failed in ways this
# investigation could not fully explain in the time available. EXPLICIT
# rules have no implicit-rule search at all: Make simply looks the exact
# target string up in its database, which is unambiguous and was
# confirmed correct and stable across every scenario in this task's own
# regression tests (see tests/build/test_unit_build_cache.py).
define unit-production-obj-rule
$(UNIT_BUILD)/$(1:.cpp=.o): $(MQSIM_SRC_ROOT)/$1 | $(UNIT_OBJ_DIRS)
	$(CXX) $(UNIT_COMMON_FLAGS) $(INCLUDES) $(UNIT_DEPFLAGS) -c $$< -o $$@
endef
$(foreach f,$(ALL_PRODUCTION_TUS),$(eval $(call unit-production-obj-rule,$f)))

# Each test's own translation unit, ALSO an explicit (non-pattern) rule
# per test for the same reason as the production objects above -- a
# pattern rule here ("$(UNIT_TEST_OBJ_DIR)/%.o: $(TEST_DIR)%.cpp") was
# tried and intermittently failed too (a different specific test each
# time, once the production objects were already made explicit and no
# longer masking it), consistent with this being a general property of
# pattern-rule prerequisite resolution at this scale in this Make version,
# not something isolated to one rule. EXTRA_<test> is applied exactly as
# before, at the one place it can matter.
define unit-test-obj-rule
$(UNIT_TEST_OBJ_DIR)/$1.o: $(TEST_DIR)$1.cpp | $(UNIT_OBJ_DIRS)
	$(CXX) $(UNIT_COMMON_FLAGS) $(EXTRA_$1) $(INCLUDES) $(UNIT_DEPFLAGS) -c $$< -o $$@
endef
$(foreach t,$(LINKED),$(eval $(call unit-test-obj-rule,$t)))

# Per-test link rule, generated once per LINKED test. $1 is the test name.
# $1 is resolved by $(call) at setup time (correct: it is this macro's own
# parameter, not a per-invocation automatic variable); $$^/$$@ are escaped
# so they resolve at each rule's own build time instead, exactly the
# convention the top-level Makefile's own make-goal template already uses.
define unit-test-link-rule
$(UNIT_TEST_BIN_DIR)/$1: $(UNIT_TEST_OBJ_DIR)/$1.o $(addprefix $(UNIT_BUILD)/,$(TU_$1:.cpp=.o)) | $(UNIT_OBJ_DIRS)
	$(CXX) $(UNIT_COMMON_FLAGS) $$^ -o $$@
endef
$(foreach t,$(LINKED),$(eval $(call unit-test-link-rule,$t)))

UNIT_TEST_BINS := $(addprefix $(UNIT_TEST_BIN_DIR)/,$(LINKED))

# Build-configuration fingerprint -- the exact race-free mechanism
# established for the top-level Makefile's own build/, applied here to
# $(UNIT_BUILD). Run as its own PRIOR PROCESS (build-unit-tests's own
# recipe, below), never as an in-graph prerequisite of the %.o pattern
# rules above -- that in-graph version was found racing GNU Make 3.81's
# `-j` scheduler (a handful of objects silently left unbuilt after a fast
# parallel rebuild). Whole-cache wipe on a genuine change, not a
# selective delete -- a selective delete was also found to leave exactly
# one file (the one not living in a nested module directory)
# unexplainably un-rebuilt; a full wipe has no such failure mode.
UNIT_BUILD_CONFIG_SENTINEL := $(UNIT_BUILD)/.build-config
UNIT_BUILD_CONFIG_CURRENT  := CXX=$(CXX) VERSION=$(shell $(CXX) --version 2>/dev/null | head -1) FLAGS=$(UNIT_COMMON_FLAGS) INCLUDES=$(INCLUDES) SRCROOT=$(MQSIM_SRC_ROOT)

.PHONY: unit-check-build-config
unit-check-build-config:
	@mkdir -p $(UNIT_BUILD)
	@if [ ! -f $(UNIT_BUILD_CONFIG_SENTINEL) ] || [ "$$(cat $(UNIT_BUILD_CONFIG_SENTINEL) 2>/dev/null)" != '$(UNIT_BUILD_CONFIG_CURRENT)' ]; then \
		echo "  unit-test build configuration changed -- clearing $(UNIT_BUILD) to force a full, correct rebuild"; \
		rm -rf $(UNIT_BUILD); \
		mkdir -p $(UNIT_BUILD); \
		echo '$(UNIT_BUILD_CONFIG_CURRENT)' > $(UNIT_BUILD_CONFIG_SENTINEL); \
	fi

# Two processes, exactly like the top-level Makefile's MQSim: check-build-
# config; @$(MAKE) build/.linked -- the config check must fully finish (and,
# if needed, finish deleting stale objects) in its OWN process before the
# object-level dependency graph below is ever evaluated, let alone built in
# parallel.
.PHONY: build-unit-tests
build-unit-tests: unit-check-build-config
	@$(MAKE) --no-print-directory _build-unit-tests-inner

.PHONY: _build-unit-tests-inner
_build-unit-tests-inner: $(UNIT_TEST_BINS)

# Selective single-test build/run. `make -C tests/unit
# test_foo` builds just that one test's binary (and whatever shared
# objects it needs that are not already cached); `make -C tests/unit
# run-test_foo` additionally runs it. Running an ALREADY-built binary with
# no Make overhead at all (e.g. to rerun after inspecting its own log) is
# simply executing $(UNIT_BUILD)/bin/<test> directly -- compilation and
# execution are kept conceptually (and literally) separate commands.
# These two patterns only resolve for tests in $(LINKED) (compile-only
# tests are never linked and have no binary to build or run this way; use
# $(COMPILE) <test>.cpp directly for those, exactly as always).
test_%: $(UNIT_TEST_BIN_DIR)/test_%
	@:

run-test_%: $(UNIT_TEST_BIN_DIR)/test_%
	@$(UNIT_TEST_BIN_DIR)/test_$*

-include $(ALL_PRODUCTION_OBJS:.o=.d)
-include $(addprefix $(UNIT_TEST_OBJ_DIR)/,$(addsuffix .d,$(LINKED)))

.PHONY: all check check-compile-only check-linked differential

all: check

check: check-compile-only check-linked

check-compile-only:
	@echo "unit: current source root  $(MQSIM_SRC_ROOT)"
	@result_rc=0; n=0; total=$(words $(COMPILE_ONLY)); \
	for t in $(COMPILE_ONLY); do \
		n=$$((n+1)); \
		case $$t in \
			test_n09_no_device_singleton) extra='$(EXTRA_test_n09_no_device_singleton)' ;; \
			*) extra='' ;; \
		esac; \
		log=`mktemp "$${TMPDIR:-/tmp}/mqsim-unit-current.XXXXXX"`; \
		if $(COMPILE) $$extra $(TEST_DIR)$$t.cpp > "$$log" 2>&1; then \
			echo "[$$n/$$total] PASS  compile      $$t"; \
		else \
			echo "[$$n/$$total] FAIL  compile      $$t"; \
			sed 's/^/                   | /' "$$log"; \
			result_rc=1; \
		fi; \
		rm -f "$$log"; \
	done; \
	exit $$result_rc

check-linked:
	@$(MAKE) --no-print-directory -k build-unit-tests; build_rc=$$?; \
	result_rc=0; \
	if [ $$build_rc -ne 0 ]; then \
		echo "unit: build-unit-tests reported failures (see compiler output above);" \
		     "any test below with no binary FAILs to build" >&2; \
	fi; \
	n=0; total=$(words $(LINKED)); \
	for t in $(LINKED); do \
		n=$$((n+1)); \
		if [ ! -x "$(UNIT_TEST_BIN_DIR)/$$t" ]; then \
			echo "[$$n/$$total] FAIL  build        $$t"; \
			result_rc=1; \
			continue; \
		fi; \
		if "$(UNIT_TEST_BIN_DIR)/$$t" < /dev/null > "$(UNIT_BUILD)/$$t.run" 2>&1; then \
			run_rc=0; \
		else \
			run_rc=$$?; \
		fi; \
		if [ $$run_rc -eq 0 ] && grep -Fqx "$(RESULT_PASS_LINE)" "$(UNIT_BUILD)/$$t.run"; then \
			echo "[$$n/$$total] PASS  run          $$t"; \
		elif [ $$run_rc -eq 0 ]; then \
			echo "[$$n/$$total] FAIL  run          $$t (exited zero without printing the completion line)"; \
			sed 's/^/                   | /' "$(UNIT_BUILD)/$$t.run"; \
			result_rc=1; \
		elif [ $$run_rc -ge 128 ]; then \
			echo "[$$n/$$total] FAIL  run          $$t (terminated by signal $$((run_rc - 128)))"; \
			sed 's/^/                   | /' "$(UNIT_BUILD)/$$t.run"; \
			result_rc=1; \
		else \
			echo "[$$n/$$total] FAIL  run          $$t (exit $$run_rc)"; \
			sed 's/^/                   | /' "$(UNIT_BUILD)/$$t.run"; \
			result_rc=1; \
		fi; \
	done; \
	exit $$result_rc

differential:
	@if [ -z "$(MQSIM_BASELINE_SRC_ROOT)" ]; then \
		echo "differential: MQSIM_BASELINE_SRC_ROOT must be set to a second src/ directory" >&2; \
		echo "differential: the compile-only arms need a root at or before $(BASELINE_REVISION_test_polymorphic_destruction); the linked arms need a newer one (see TU_INTRODUCED_AFTER_BASELINE)" >&2; \
		echo "differential: this target never creates one -- point the variable at a tree you have already materialised" >&2; \
		exit 2; \
	fi
	@$(MAKE) --no-print-directory check
	@echo "unit: baseline source root $(MQSIM_BASELINE_SRC_ROOT)"
	@result_rc=0; \
	for t in $(COMPILE_ONLY); do \
		extra=''; \
		case $$t in \
			test_polymorphic_destruction) expect='$(EXPECT_test_polymorphic_destruction)'; since='$(BASELINE_REVISION_test_polymorphic_destruction)' ;; \
			test_memory_transfer_info_init) expect='$(EXPECT_test_memory_transfer_info_init)'; since='$(BASELINE_REVISION_test_memory_transfer_info_init)' ;; \
			test_n07_request_queue_key_type) expect='$(EXPECT_test_n07_request_queue_key_type)'; since='$(BASELINE_REVISION_test_n07_request_queue_key_type)' ;; \
			test_n09_no_device_singleton) expect='$(EXPECT_test_n09_no_device_singleton)'; since='$(BASELINE_REVISION_test_n09_no_device_singleton)'; extra='$(EXTRA_test_n09_no_device_singleton)' ;; \
			test_n13_physical_page_address_copy) expect='$(EXPECT_test_n13_physical_page_address_copy)'; since='$(BASELINE_REVISION_test_n13_physical_page_address_copy)' ;; \
			*) echo "differential: no expected diagnostic recorded for $$t" >&2; exit 2 ;; \
		esac; \
		log=`mktemp "$${TMPDIR:-/tmp}/mqsim-unit-baseline.XXXXXX"`; \
		if $(BASELINE_COMPILE) $$extra $(TEST_DIR)$$t.cpp > "$$log" 2>&1; then \
			echo "FAIL  differential  $$t: compiled against the baseline source root, so this test does not distinguish the two trees"; \
			echo "                   | the property this arm detects was introduced after $$since, so only a baseline root at or before $$since separates the trees here; MQSIM_BASELINE_SRC_ROOT is newer than that"; \
			result_rc=1; \
		elif grep -E -q "$$expect" "$$log"; then \
			echo "PASS  differential  $$t: baseline rejected it with the intended diagnostic"; \
		else \
			echo "FAIL  differential  $$t: baseline rejected it, but not for the intended reason"; \
			sed 's/^/                   | /' "$$log"; \
			result_rc=1; \
		fi; \
		rm -f "$$log"; \
	done; \
	builddir=`mktemp -d "$${TMPDIR:-/tmp}/mqsim-unit-baseline-build.XXXXXX"` || exit 2; \
	if [ -z "$$builddir" ] || [ ! -d "$$builddir" ]; then \
		echo "differential: could not create a temporary build directory" >&2; exit 2; \
	fi; \
	trap 'rm -rf "$$builddir"' EXIT; \
	for t in $(LINKED_CURRENT_ONLY); do \
		echo "SKIP  differential  $$t: current-only test, the baseline source root has no such API"; \
	done; \
	for t in $(LINKED_DIFFERENTIAL); do \
		extra=""; \
		case "$$t" in \
			test_overfull_write_cmt_readmission) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_overfull_write_cmt_readmission))"; \
				extra='$(EXTRA_test_overfull_write_cmt_readmission)'; \
				trigger='$(EXPECT_TRIGGER_test_overfull_write_cmt_readmission)' ;; \
			test_mapping_writeback_placement_identity) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_mapping_writeback_placement_identity))"; \
				trigger='$(EXPECT_TRIGGER_test_mapping_writeback_placement_identity)' ;; \
			test_translation_page_range_contract) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_translation_page_range_contract))"; \
				trigger='$(EXPECT_TRIGGER_test_translation_page_range_contract)' ;; \
			test_fdp_initial_isolation_seal) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_fdp_initial_isolation_seal))"; \
				trigger='$(EXPECT_TRIGGER_test_fdp_initial_isolation_seal)' ;; \
			test_device_parameter_key_roundtrip) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_device_parameter_key_roundtrip))"; \
				trigger='$(EXPECT_TRIGGER_test_device_parameter_key_roundtrip)' ;; \
			test_builder_gcwl_binding) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_builder_gcwl_binding))"; \
				extra='$(EXTRA_test_builder_gcwl_binding)'; \
				trigger='$(EXPECT_TRIGGER_test_builder_gcwl_binding)' ;; \
			test_oneshot_seal_erase_conservation) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_oneshot_seal_erase_conservation))"; \
				trigger='$(EXPECT_TRIGGER_test_oneshot_seal_erase_conservation)' ;; \
			test_translation_directory_bounds) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_translation_directory_bounds))"; \
				trigger='$(EXPECT_TRIGGER_test_translation_directory_bounds)' ;; \
			test_overfull_drain_gc_barrier) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_overfull_drain_gc_barrier))"; \
				trigger='$(EXPECT_TRIGGER_test_overfull_drain_gc_barrier)' ;; \
			test_phy_suspend_bookkeeping) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_phy_suspend_bookkeeping))"; \
				trigger='$(EXPECT_TRIGGER_test_phy_suspend_bookkeeping)' ;; \
			test_oneshot_replacement_block_type) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_oneshot_replacement_block_type))"; \
				trigger='$(EXPECT_TRIGGER_test_oneshot_replacement_block_type)' ;; \
			test_oneshot_seal_page_accounting) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_oneshot_seal_page_accounting))"; \
				trigger='$(EXPECT_TRIGGER_test_oneshot_seal_page_accounting)' ;; \
			test_tsu_queue_ownership) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_tsu_queue_ownership))"; \
				trigger='$(EXPECT_TRIGGER_test_tsu_queue_ownership)' ;; \
			test_queue_probe_contract) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_queue_probe_contract))"; \
				trigger='$(EXPECT_TRIGGER_test_queue_probe_contract)' ;; \
			test_tsu_priority_fallback) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_tsu_priority_fallback))"; \
				trigger='$(EXPECT_TRIGGER_test_tsu_priority_fallback)' ;; \
			test_component_callback_isolation) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_component_callback_isolation))"; \
				trigger='$(EXPECT_TRIGGER_test_component_callback_isolation)' ;; \
			test_host_completion_queue_identity) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_host_completion_queue_identity))"; \
				trigger='$(EXPECT_TRIGGER_test_host_completion_queue_identity)' ;; \
			test_plane_allocation_groups) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_plane_allocation_groups))"; \
				trigger='$(EXPECT_TRIGGER_test_plane_allocation_groups)' ;; \
			test_ftl_preconditioning_seed) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_ftl_preconditioning_seed))"; \
				trigger='$(EXPECT_TRIGGER_test_ftl_preconditioning_seed)' ;; \
			test_random_generator_seed) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_random_generator_seed))"; \
				trigger='$(EXPECT_TRIGGER_test_random_generator_seed)' ;; \
			test_erase_histogram_ownership) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_erase_histogram_ownership))"; \
				trigger='$(EXPECT_TRIGGER_test_erase_histogram_ownership)' ;; \
			test_two_live_ftls) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_two_live_ftls))"; \
				trigger='$(EXPECT_TRIGGER_test_two_live_ftls)' ;; \
			test_backend_write_dma_association) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_backend_write_dma_association))"; \
				trigger='$(EXPECT_TRIGGER_test_backend_write_dma_association)' ;; \
			test_q05_zero_execution_page_movement_average) \
				tus="$(addprefix $(MQSIM_BASELINE_SRC_ROOT)/,$(TU_test_q05_zero_execution_page_movement_average))"; \
				trigger='$(EXPECT_TRIGGER_test_q05_zero_execution_page_movement_average)' ;; \
			*) echo "differential: no translation-unit list recorded for $$t" >&2; exit 2 ;; \
		esac; \
		baseline_tus=""; missing=""; dropped=""; \
		for tu in $$tus; do \
			if [ -f "$$tu" ]; then \
				baseline_tus="$$baseline_tus $$tu"; \
			else \
				introduced=0; \
				for known in $(TU_INTRODUCED_AFTER_BASELINE); do \
					case "$$tu" in */$$known) introduced=1 ;; esac; \
				done; \
				if [ $$introduced -eq 1 ]; then \
					dropped="$$dropped $$known"; \
				else \
					missing="$$missing $$tu"; \
				fi; \
			fi; \
		done; \
		if [ -n "$$missing" ]; then \
			echo "FAIL  differential  $$t: a REQUIRED baseline source is missing, which is not the same as a source the baseline revision never had:$$missing"; \
			result_rc=1; \
			continue; \
		fi; \
		if [ -n "$$dropped" ]; then \
			echo "NOTE  differential  $$t: omitted from the baseline closure (introduced after the baseline revision, which neither had nor needed it):$$dropped"; \
		fi; \
		if ! $(BASELINE_LINK) $$extra $(TEST_DIR)$$t.cpp $$baseline_tus -o "$$builddir/$$t" > "$$builddir/$$t.build" 2>&1; then \
			echo "FAIL  differential  $$t: the test does not build against the baseline source root, so it is NOT a valid differential"; \
			sed 's/^/                   | /' "$$builddir/$$t.build"; \
			result_rc=1; \
			continue; \
		fi; \
		if "$$builddir/$$t" < /dev/null > "$$builddir/$$t.run" 2>&1; then \
			run_rc=0; \
		else \
			run_rc=$$?; \
		fi; \
		if [ $$run_rc -eq 0 ]; then \
			echo "FAIL  differential  $$t: the baseline executable succeeded, so this test does not distinguish the two trees"; \
			result_rc=1; \
		elif grep -Fqx "$(RESULT_PASS_LINE)" "$$builddir/$$t.run"; then \
			echo "FAIL  differential  $$t: every assertion completed successfully against the baseline and only a later failure made the process exit non-zero, so this is not evidence about the behaviour under test"; \
			sed 's/^/                   | /' "$$builddir/$$t.run"; \
			result_rc=1; \
		elif ! grep -Fqx "$$trigger" "$$builddir/$$t.run"; then \
			echo "FAIL  differential  $$t: the baseline failed before reaching the production call it is meant to exercise (expected trigger line: $$trigger)"; \
			sed 's/^/                   | /' "$$builddir/$$t.run"; \
			result_rc=1; \
		else \
			echo "PASS  differential  $$t: baseline reached the expected production call, did not complete its assertions, and failed"; \
		fi; \
	done; \
	exit $$result_rc
