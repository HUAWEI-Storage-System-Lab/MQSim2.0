#ifndef STATS_H
#define STATS_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "FDPPlacementIdentifierType.h"
#include "SSD_Defs.h"

namespace SSD_Components
{
	// How many blocks in each plane carry each erase count.
	//
	// This is per-device state: a bin is a (channel, chip, die, plane, erase
	// count) of one flash array, its extent comes from that device's geometry,
	// and one device's erase events must never move another device's bins.  It
	// used to be a class-static `unsigned int*****` on Stats, allocated by
	// Stats::InitStats from an FTL constructor and freed by Stats::ClearStats
	// from that FTL's destructor.  With two live FTLs - which every SplitFTL or
	// JBOF configuration with SSD_Device_Count > 1 builds - the second
	// construction overwrote the pointer and leaked the first array, both
	// devices then wrote the same bins, and the second destructor freed storage
	// the first had already released.
	//
	// An FTL now owns one of these by value.  One flat allocation, released
	// exactly once by the vector, with no order dependence between devices.
	class BlockEraseHistogram
	{
	public:
		BlockEraseHistogram(unsigned int channel_count,
			unsigned int chips_per_channel,
			unsigned int dies_per_chip,
			unsigned int planes_per_die,
			unsigned int blocks_per_plane,
			unsigned int pages_per_block,
			unsigned int max_allowed_block_erase_count);

		// Copying would duplicate one device's counters onto another object and
		// invite exactly the sharing this replaces, so it is refused outright.
		BlockEraseHistogram(const BlockEraseHistogram&) = delete;
		BlockEraseHistogram& operator=(const BlockEraseHistogram&) = delete;

		// A block in this plane moved from one erase count to the next: one fewer
		// block at `erase_count_before`, one more at `erase_count_after`.  A count
		// at or beyond the configured maximum has no bin and is ignored; the
		// previous raw array indexed past its end in that case.
		void RecordBlockErased(unsigned int channel, unsigned int chip,
			unsigned int die, unsigned int plane,
			unsigned int erase_count_before, unsigned int erase_count_after);

		// Blocks in this plane whose erase count is `erase_count`.  Zero for an
		// address or a count outside this device's geometry.
		unsigned int BlocksWithEraseCount(unsigned int channel, unsigned int chip,
			unsigned int die, unsigned int plane, unsigned int erase_count) const;

		unsigned int MaxAllowedBlockEraseCount() const { return bins_per_plane_; }
		unsigned int PlaneCount() const
		{
			return channel_count_ * chips_per_channel_ * dies_per_chip_ * planes_per_die_;
		}
		std::size_t BinCount() const { return bins_.size(); }

	private:
		// npos when the address or the count is outside this device's geometry.
		std::size_t BinIndex(unsigned int channel, unsigned int chip, unsigned int die,
			unsigned int plane, unsigned int erase_count) const;

		unsigned int channel_count_;
		unsigned int chips_per_channel_;
		unsigned int dies_per_chip_;
		unsigned int planes_per_die_;
		unsigned int bins_per_plane_;
		// One flat allocation, owned and released by the vector.
		std::vector<unsigned int> bins_;
	};

	// One device's statistics.
	//
	// Every counter here belongs to a single flash device: the commands its own
	// PHY issued, the mapping traffic and CMT activity of its own address
	// mapping unit, the executions of its own garbage collection and wear
	// levelling unit.  FTL::ReportResultsInXML emits all of them inside that
	// device's own result block, and SSDDevice::ReportResultsInXML derives its
	// write amplification from three of them.
	//
	// They used to be class-static members of a never-instantiated `Stats`, so
	// the storage was process-wide while the meaning was per device.  In any
	// configuration with more than one device - which buildSimpleSplitFTL and
	// buildJBOF create by calling buildSSDDevice in a loop - every device's
	// components incremented one shared set, and every device then reported the
	// sum over all of them as if it were its own.
	//
	// An SSDDevice owns one of these by value and hands a reference to the four
	// components that touch it.  The device is constructed before all of them
	// and destroyed after all of them, so the reference is valid for as long as
	// any holder exists and no destruction order matters.
	class DeviceStats
	{
	public:
		// Zero at construction, so a device starts counting from a defined state
		// without anyone having to call a reset first.
		DeviceStats() = default;

		// Copying a device's counters onto another object would reintroduce
		// exactly the sharing this replaces.
		DeviceStats(const DeviceStats&) = delete;
		DeviceStats& operator=(const DeviceStats&) = delete;

		// Back to the initial state.  Nothing in the simulator calls this today -
		// construction is the only initialisation - but a reset that touches one
		// device only is the shape the old static InitStats could not have.
		void Reset();

		// Resets the process-wide counters below.  It no longer takes a geometry:
		// the only thing it sized was the erase histogram, which an FTL now owns.
		// ClearStats is gone with it - freeing that array was its whole body.
		unsigned long IssuedSingleReadCMD = 0, IssuedCopybackReadCMD = 0, IssuedInterleaveReadCMD = 0, IssuedMultiplaneReadCMD = 0, IssuedMultiplaneCopybackReadCMD = 0;
		unsigned long IssuedUserIOReadTransaction = 0, IssuedMappingReadTransaction = 0, IssuedGCReadTransaction = 0;
        unsigned long IssuedSingleProgramCMD = 0, IssuedInterleaveProgramCMD = 0, IssuedMultiplaneProgramCMD = 0, IssuedInterleaveMultiplaneProgramCMD = 0, IssuedCopybackProgramCMD = 0, IssuedMultiplaneCopybackProgramCMD = 0;
        /* One-shot programming issues its own NAND commands, CMD_PROGRAM_PAGE_ONE_SHOT
         * and CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE, and they are not the ordinary
         * program commands above: a one-shot command programs every page of a wordline
         * in a single operation.  They had no counter at all, so a QLC or TLC device
         * with one-shot programming enabled -- the shipped configuration -- reported
         * zero program commands while issuing thousands (Q-12).  Counted here rather
         * than folded into IssuedSingleProgramCMD/IssuedMultiplaneProgramCMD, which keep
         * their existing meaning of ordinary single and multiplane programs.
         *
         * One increment per issued COMMAND, at the point its command code is chosen,
         * exactly as the ordinary program counters are incremented.  A multiplane
         * one-shot command covers several transactions and counts once. */
        unsigned long IssuedSinglePlaneOneShotProgramCMD = 0, IssuedMultiplaneOneShotProgramCMD = 0;
        unsigned long IssuedUserIOProgramTransaction = 0, IssuedMappingProgramTransaction = 0, IssuedGCProgramTransaction = 0;
        unsigned long IssuedEraseCMD = 0, IssuedInterleaveEraseCMD = 0, IssuedMultiplaneEraseCMD = 0, IssuedInterleaveMultiplaneEraseCMD = 0;

		unsigned long IssuedSuspendProgramCMD = 0, IssuedSuspendEraseCMD = 0;

		unsigned long Total_flash_reads_for_mapping = 0, Total_flash_writes_for_mapping = 0;
		unsigned long Total_flash_reads_for_mapping_per_stream[MAX_SUPPORT_STREAMS] = {}, Total_flash_writes_for_mapping_per_stream[MAX_SUPPORT_STREAMS] = {};

		unsigned int CMT_hits = 0, readTR_CMT_hits = 0, writeTR_CMT_hits = 0;
		unsigned int CMT_miss = 0, readTR_CMT_miss = 0, writeTR_CMT_miss = 0;
		unsigned int total_CMT_queries = 0, total_readTR_CMT_queries = 0, total_writeTR_CMT_queries = 0;
		
		unsigned int CMT_hits_per_stream[MAX_SUPPORT_STREAMS] = {}, readTR_CMT_hits_per_stream[MAX_SUPPORT_STREAMS] = {}, writeTR_CMT_hits_per_stream[MAX_SUPPORT_STREAMS] = {};
		unsigned int CMT_miss_per_stream[MAX_SUPPORT_STREAMS] = {}, readTR_CMT_miss_per_stream[MAX_SUPPORT_STREAMS] = {}, writeTR_CMT_miss_per_stream[MAX_SUPPORT_STREAMS] = {};
		unsigned int total_CMT_queries_per_stream[MAX_SUPPORT_STREAMS] = {}, total_readTR_CMT_queries_per_stream[MAX_SUPPORT_STREAMS] = {}, total_writeTR_CMT_queries_per_stream[MAX_SUPPORT_STREAMS] = {};
		

		unsigned int Total_gc_executions = 0, Total_gc_executions_per_stream[MAX_SUPPORT_STREAMS] = {};
		unsigned int Total_page_movements_for_gc = 0, Total_gc_page_movements_per_stream[MAX_SUPPORT_STREAMS] = {};

		// Valid pages physically copied by garbage collection, attributed to the
		// reclaim unit handle of the block the page was copied OUT OF - that is,
		// whose placement stream's blocks GC has to clean survivors out of.
		//
		// Sized from FDPPlacementIdentifierType::HANDLE_COUNT, the same constant
		// FlashBlockManagerFDP::NRUH_ takes its value from, so the bound has a
		// definition in the model rather than being chosen.  The original
		// implementation used a bare 16 and tested `handle < 16`, which silently
		// discarded every copy outside it - in a MULTI_STREAM or ZNS run, where
		// blocks carry FDPPlacementIdentifierType::INVALID_VALUE, that is every copy.
		// Nothing is discarded here: the two counters below take what the array
		// cannot, and all three are reported.
		//
		// Plain arrays and scalars, deliberately: tests/unit/test_device_stats_ownership
		// asserts that a fresh device and a Reset device are byte-for-byte identical
		// over the whole object, which is how "no counter was missed" is checked
		// without naming members.  A std::map would have made that comparison
		// meaningless.
		unsigned long GC_page_copies_per_ruh[FDPPlacementIdentifierType::HANDLE_COUNT] = {};

		// Copies out of blocks carrying no FDP identity at all - the whole statistic
		// in a configuration without FDP.  Kept apart from the array rather than
		// folded into a handle so that "this configuration has no reclaim unit
		// handles" reports as its own fact.
		unsigned long GC_page_copies_with_no_ruh = 0;

		// A handle inside the valid range but outside the array cannot occur while
		// the array is sized from the same constant the block manager uses.  If the
		// two ever drift apart this counts the difference instead of losing it, and
		// the report shows it.
		unsigned long GC_page_copies_with_unknown_ruh = 0;

		// One copied page, counted once, in both the total and its handle's bucket.
		// Both GC execution paths call this instead of incrementing the total
		// directly, so the per-handle values plus the two counters above always sum
		// to Total_page_movements_for_gc, by construction rather than by agreement.
		void RecordGcPageCopy(uint16_t reclaim_unit_handle);

		unsigned int Total_wl_executions = 0, Total_wl_executions_per_stream[MAX_SUPPORT_STREAMS] = {};
		unsigned int Total_page_movements_for_wl = 0, Total_wl_page_movements_per_stream[MAX_SUPPORT_STREAMS] = {};

		/* M2.5 Checkpoint 4.  pSLC fold-back counters, kept entirely separate from
		 * the native GC/WL counters above: fold-back's internal transactions reuse
		 * Transaction_Source_Type::GC_WL (the same queueing, dispatch, and barrier
		 * machinery as native GC -- see GCAndWLUnitPageLevel::CheckFoldbackRequired),
		 * so the completion handler distinguishes the two by the SOURCE block's own
		 * Mode and records into these instead of Total_gc_executions/
		 * Total_page_movements_for_gc/RecordGcPageCopy whenever that block is PSLC.
		 * Nothing here is double-counted against the native counters: each
		 * completed transaction is recorded exactly once, into exactly one set. */
		unsigned long Total_pslc_host_writes = 0;
		unsigned long Total_pslc_native_bypass_writes = 0;
		unsigned long Total_foldback_victims = 0;
		unsigned long Total_foldback_pages_read = 0;
		unsigned long Total_foldback_pages_written = 0;
		unsigned long Total_pslc_blocks_reclaimed = 0;
		unsigned long Total_pslc_erase_count = 0;
		// Incremented each time CheckFoldbackRequired finds an eligible victim but
		// the native-destination reservation (Stage 3) refuses it -- the migration
		// is deferred, not attempted, and no LPA lock is taken.
		unsigned long Total_foldback_reservation_denied = 0;
		// Peak percent-occupancy of the pSLC pool observed on any plane, over the
		// whole run -- a snapshot maximum, not a running sum.
		unsigned int Max_pslc_occupancy_percent = 0;
		// Peak number of fold-back page-copies simultaneously in flight (read
		// issued, destination write not yet completed) across every plane, over
		// the whole run -- the "maximum pending migration work" Stage 9 asks for.
		unsigned int Max_foldback_pages_in_flight = 0;
		unsigned int Current_foldback_pages_in_flight = 0;

		// Called once per valid page, at the point fold-back submits its source
		// read (mirroring RecordGcPageCopy's own timing: at trigger, not at
		// completion) -- increments Total_foldback_pages_read and the in-flight
		// gauge together, since both become true at the same instant. The
		// matching write-side increment (Total_foldback_pages_written, and the
		// in-flight gauge's decrement) happens directly at the destination
		// program's completion, in GCAndWLUnitBase's completion handler, since
		// that is a materially later point in simulated time and collapsing the
		// two into one call would misreport work as done before it is.
		void RecordFoldbackPageCopyIssued();

	};
}

#endif // !STATS_H
