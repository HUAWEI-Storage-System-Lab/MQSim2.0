#ifndef ZONEMANAGER_H
#define ZONEMANAGER_H

#include <cstdint>
#include <string>
#include <vector>
#include <list>

#include "SSD_Defs.h"
#include "ZoneState.h"
#include "../utils/XMLWriter.h"

namespace SSD_Components
{
	class ZNSConfig;
	class FlashBlockManagerZNS;

	// Runtime state for a single zone.
	struct Zone
	{
		unsigned int zone_id;
		ZoneState state;
		// write_offset_sectors is the in-zone offset (0 .. zone_capacity_sectors).
		// The "absolute" write pointer LBA is zone_id*zone_size_sectors + write_offset_sectors.
		unsigned int write_offset_sectors;
		// Count of host write sectors that landed in this zone (cumulative across resets).
		uint64_t cumulative_write_sectors;
	};

	// ZoneManager owns the dynamic zone state and ZNS-level counters. It is also
	// the source of truth for the <SSDDevice.ZNS> XML report subsection.
	//
	// In P2 the manager is an *observer*: writes still flow through the existing
	// multi-stream block manager / AMU; the manager only watches the user-IO
	// stream to keep zone state in sync. P3+ replaces this with proper ZNS
	// physical placement, but the observer-side API stays the same.
	//
	// Single-threaded by construction (matches MQSim's discrete-event model).
	class ZoneManager
	{
	public:
		explicit ZoneManager(const ZNSConfig* config);

		void SetFlashBlockManagerZNS(FlashBlockManagerZNS* fbm) noexcept { fbm_zns_ = fbm; }

		// LBA -> zone-id mapping. Uses ZoneSizeSectors() (the power-of-two LBA
		// stride), not ZoneCapacitySectors(), to match NVMe ZNS host expectations.
		unsigned int ZoneIdForLBA(LHA_type lba) const noexcept;
		// Starting LBA of a zone.
		LHA_type ZoneStartLBA(unsigned int zone_id) const noexcept;

		// Sentinel for OnUserWrite/OnUserRead overloads that skip per-flow LBA
		// partition checks (e.g. Zone_Mgmt_Script replay, legacy two-arg API).
		static constexpr stream_id_type kStreamPartitionObserverDisabled =
			static_cast<stream_id_type>(-1);

		// User-write observer. May span multiple zones; we walk per-zone and
		// update state/WP for each chunk. P2 does not enforce sequentiality;
		// P4 will toggle a strict mode that increments sequential_write_violations_.
		//
		// NOTE: this is the logical-only observer used by Zone_Mgmt_Script replay
		// (IOFlowZNS::replayZnsScript) and by preconditioning's own bookkeeping. It
		// is intentionally non-fatal (records a violation counter and skips the
		// offending chunk) because that is the established, tested behavior for
		// those callers. The native host-write path (HostInterfaceNVMe::
		// segmentUserRequest) does NOT call this -- see AdmitAndCommitNativeUserWrite
		// below, which is the single authoritative gate for real flash-bound writes.
		void OnUserWrite(LHA_type start_lba, unsigned int size_sectors);
		void OnUserWrite(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors);

		// Why a native write needed an admission decision distinct from the above:
		// a native host write must never let any flash transaction be constructed
		// for a request this call rejects, and a 16-page request that is legal for
		// 12 pages and illegal for 4 must be rejected as a whole, not partially
		// applied. OnUserWrite's silent per-chunk skip is right for script replay
		// (where there is no flash transaction downstream to suppress) and wrong
		// here (where there is).
		enum class ZoneWriteViolationKind
		{
			NONE,
			OUT_OF_NAMESPACE,       // the LBA resolves to a zone past the configured namespace
			NOT_WRITABLE,           // the zone's state forbids writes (FULL, READ_ONLY, OFFLINE, ...)
			SEQUENTIAL_MISALIGNED,  // the chunk's in-zone start offset does not match the write pointer
			CAPACITY_EXCEEDED,      // the chunk would extend past zone capacity (includes the
			                        // unmapped [capacity, size) padding tail)
			RESOURCE_LIMIT,         // opening/activating the zone would exceed MAR, or exceed MOR
			                        // with no implicit-open victim available to evict
			CROSSES_ZONE_BOUNDARY,  // the request's first and last sector resolve to different
			                        // zones -- real ZNS forbids a single command from spanning a
			                        // zone boundary; rejected before any per-chunk validation runs
		};

		struct ZoneWriteAdmission
		{
			bool admitted = false;
			ZoneWriteViolationKind violation = ZoneWriteViolationKind::NONE;
			unsigned int zone_id = 0;
			unsigned int offset_in_zone = 0;
			unsigned int write_pointer = 0;
			unsigned int zone_capacity = 0;
			unsigned int request_chunk = 0;
		};

		// The one authoritative admission decision for a native host write. Must be
		// called, and must report admitted==true, before any flash transaction for
		// this request is constructed.
		//
		// Phase 0 (cross-zone pre-check, before any per-chunk walk) rejects the
		// whole request outright if its first and last sector resolve to different
		// zones -- a real ZNS device never accepts a single command spanning a
		// zone boundary. This also closes a cumulative MAR/MOR bypass that the
		// old per-chunk walk alone could not: a chunked walk validates each zone's
		// resource check against the SAME pre-request baseline (current_active_/
		// open_zones_ only change in Phase 2's commit, which has not run yet), so
		// two zones that individually looked admissible under the limit could
		// together exceed it. With at most one zone per request, that can no
		// longer happen, and native requests now require at most one zone-opening
		// transition.
		//
		// Phase 1 (pure validation) walks every per-zone chunk of [start_lba,
		// start_lba+size_sectors) against the CURRENT, unmodified zone state and
		// requires every chunk to be legal. If any chunk fails, nothing has been
		// mutated -- not even the chunks that were legal -- and the admission is
		// rejected as a whole (atomic at the request level, per the 16-page-request-
		// into-a-12-page-zone case).
		//
		// Phase 2 (commit) only runs if phase 1 admitted the whole request. It
		// re-walks the same, now-guaranteed-legal chunks and performs exactly the
		// state mutations OnUserWrite's legal path already performs (advance WP,
		// zone-state transitions), once, synchronously, before returning -- so a
		// second write to the same zone, admitted immediately afterward in the
		// same call stack, sees this write's already-advanced WP.
		ZoneWriteAdmission AdmitAndCommitNativeUserWrite(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors);

		// User-read observer. P2 only updates a counter; P3 will short-circuit
		// reads past WP / inside the unmapped tail.
		void OnUserRead(LHA_type start_lba, unsigned int size_sectors);
		void OnUserRead(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors);

		// Explicit zone management. Hooked up by P4 (Zone_Mgmt_Script replay
		// in IOFlowSynthetic) and later phases (real NVMe opcode decoding).
		void OnZoneOpen(unsigned int zone_id);
		void OnZoneClose(unsigned int zone_id);
		void OnZoneFinish(unsigned int zone_id);
		// Returns true iff the reset should actually trigger a flash erase
		// (i.e., the zone had non-trivial state). For an EMPTY zone we return
		// false so the caller knows no erase is needed -- this is the C04
		// "reset empty zone" path.
		bool OnZoneReset(unsigned int zone_id);
		// P4: Zone Append. Always advances the WP; the host learns the
		// assigned LBA from the completion (out of scope for this shim
		// since we don't synthesize CQEs yet). Increments ZASL_Violations if
		// size_sectors exceeds the configured Zone Append Size Limit; the
		// op is then a no-op (no state change, no WP advance).
		void OnZoneAppend(unsigned int zone_id, unsigned int size_sectors);
		// P4: Zone Mgmt Receive REPORT_ZONES. Just bumps the counter --
		// hosts don't otherwise observe the descriptor list in our test
		// fixtures.
		void OnReportZones() noexcept { ++total_report_zones_commands_; }

		// Preconditioning entry.  This is INITIALIZATION, not host I/O: it places a
		// zone directly into the state a sequential writer would have left it in,
		// without a command, without advancing simulated time, and without touching
		// any host-visible counter.  `written_sectors` is a legal sequential prefix
		// of the zone, so the resulting state is one the device could have reached
		// on its own -- full zones rest FULL, a partially written zone rests CLOSED,
		// which is where a zone with data sits when nothing is writing to it and is
		// the only resting state that does not consume an open-zone resource.
		void PreconditionZoneWritten(unsigned int zone_id, unsigned int written_sectors);

		// Read-only inspection (used by tests / debug; not yet by any other module).
		const std::vector<Zone>& Zones() const noexcept { return zones_; }
		uint64_t SequentialWriteViolations() const noexcept { return sequential_write_violations_; }
		uint64_t TotalZoneResets() const noexcept { return total_zone_resets_; }
		uint64_t TotalImplicitCloses() const noexcept { return total_implicit_closes_; }
		uint64_t TotalZoneAppends() const noexcept { return total_zone_appends_; }
		uint64_t TotalReportZonesCommands() const noexcept { return total_report_zones_commands_; }
		unsigned int MaxConcurrentOpenObserved() const noexcept { return max_concurrent_open_observed_; }
		unsigned int MaxConcurrentActiveObserved() const noexcept { return max_concurrent_active_observed_; }

		// Emit <SSDDevice.ZNS ...><Zone_State_Histogram .../></SSDDevice.ZNS>.
		// name_prefix is the parent SSDDevice's SimObject ID; the tag becomes
		// "<prefix>.ZNS" to match the existing subsection naming convention.
		// P5: `write_amplification_factor_times_1000` is (user+gc+map program
		// transactions)*1000/user (rounded down), or 1000 when user==0 --
		// that zero-denominator case is reported as a placeholder value, not
		// a measured one, which is exactly what `write_amplification_valid`
		// (additive: existing consumers of the field
		// above are unaffected) distinguishes: false when user==0 (the field
		// above is a placeholder, not a measurement), true otherwise. Any
		// consumer of write_amplification_factor_times_1000 that cares
		// whether it is a real measurement should check this field first,
		// rather than inferring "no writes happened" from a value of 1000.
		// `max_erase_count_difference_across_blocks` is max(Erase_count)-min
		// across all physical blocks (computed by FlashBlockManagerBase).
		void ReportResultsInXML(const std::string& name_prefix, Utils::XmlWriter& xmlwriter,
			unsigned int write_amplification_factor_times_1000,
			bool write_amplification_valid,
			unsigned int max_erase_count_difference_across_blocks) const;

	private:
		// Transition a zone to a new state, keeping the open/active counters in
		// sync and updating the running maxima. Returns true if the state
		// actually changed.
		bool transitionTo(Zone& z, ZoneState new_state);

		void TouchImplicitOpenZone(unsigned int zone_id);

		// Recompute open/active counts from scratch -- only used after bulk
		// operations like reset that may flip multiple zones at once.
		void recountConcurrency();

		// P6: if address partitioning is active, count host I/O whose global LBA
		// range is not fully contained in the stream's allocated LHA window.
		void considerFlowPartitionForUserRange(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors);

		// Pure (non-mutating) prediction of whether promoting `z` out of
		// EMPTY/CLOSED would be admitted under the configured MAR/MOR limits.
		// Mirrors transitionTo's own MAR/MOR arithmetic without performing any
		// mutation -- used only by AdmitAndCommitNativeUserWrite's validation
		// phase, so it can tell, before touching any state, whether the matching
		// commit-phase transitionTo() call is guaranteed to succeed.
		bool wouldAdmitImplicitOpen(const Zone& z) const;

		const ZNSConfig* config_;
		FlashBlockManagerZNS* fbm_zns_{ nullptr };
		std::vector<Zone> zones_;
		// Running counters (must match the attribute names emitted in ReportResultsInXML).
		uint64_t sequential_write_violations_ = 0;
		uint64_t zone_boundary_violations_ = 0;
		uint64_t zasl_violations_ = 0;
		uint64_t mar_violations_ = 0;
		uint64_t total_zone_resets_ = 0;
		uint64_t total_implicit_closes_ = 0;
		uint64_t zone_opens_ = 0;
		uint64_t zone_closes_ = 0;
		uint64_t zone_finishes_ = 0;
		uint64_t zone_resets_no_op_ = 0; // resets on EMPTY zones (no erase issued)
		uint64_t total_zone_appends_ = 0; // P4: Zone Append commands accepted (excluding ZASL fails)
		uint64_t total_report_zones_commands_ = 0; // P4: Zone Mgmt Receive REPORT_ZONES
		uint64_t implicit_open_closures_ = 0; // MOR-driven implicit closes (P7)
		uint64_t flow_zone_crosstalk_ = 0; // P6: user I/O outside the flow's LHA partition

		// Current live counts -- maintained incrementally by transitionTo().
		unsigned int current_open_zones_ = 0;
		unsigned int current_active_zones_ = 0;
		unsigned int max_concurrent_open_observed_ = 0;
		unsigned int max_concurrent_active_observed_ = 0;

		std::list<unsigned int> implicit_open_lru_;
	};
}

#endif // !ZONEMANAGER_H
