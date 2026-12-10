#include "Stats.h"

#include "FDPPlacementIdentifierType.h"


namespace SSD_Components
{
	BlockEraseHistogram::BlockEraseHistogram(unsigned int channel_count,
		unsigned int chips_per_channel, unsigned int dies_per_chip, unsigned int planes_per_die,
		unsigned int blocks_per_plane, unsigned int pages_per_block,
		unsigned int max_allowed_block_erase_count)
		: channel_count_(channel_count), chips_per_channel_(chips_per_channel),
		  dies_per_chip_(dies_per_chip), planes_per_die_(planes_per_die),
		  bins_per_plane_(max_allowed_block_erase_count),
		  bins_((std::size_t)channel_count * chips_per_channel * dies_per_chip * planes_per_die
			* max_allowed_block_erase_count, 0u)
	{
		// Bin 0 of every plane starts at blocks_per_plane * pages_per_block, which is
		// what the class-static version seeded it with and is preserved here so this
		// change stays an ownership change and nothing else.
		//
		// Note that the value counts *pages* while RecordBlockErased moves *blocks*,
		// one per erase, so the two disagree about what a bin holds.  The
		// inconsistency is older than this change and has never been observable,
		// because nothing reads the histogram; it is recorded in the stabilization
		// notes rather than altered here.
		if (bins_per_plane_ == 0) {
			return;
		}
		const unsigned int initial = blocks_per_plane * pages_per_block;
		for (std::size_t plane = 0; plane < bins_.size() / bins_per_plane_; plane++) {
			bins_[plane * bins_per_plane_] = initial;
		}
	}

	std::size_t BlockEraseHistogram::BinIndex(unsigned int channel, unsigned int chip,
		unsigned int die, unsigned int plane, unsigned int erase_count) const
	{
		if (channel >= channel_count_ || chip >= chips_per_channel_
			|| die >= dies_per_chip_ || plane >= planes_per_die_
			|| erase_count >= bins_per_plane_) {
			return (std::size_t)-1;
		}
		const std::size_t plane_index =
			(((std::size_t)channel * chips_per_channel_ + chip) * dies_per_chip_ + die)
				* planes_per_die_ + plane;
		return plane_index * bins_per_plane_ + erase_count;
	}

	void BlockEraseHistogram::RecordBlockErased(unsigned int channel, unsigned int chip,
		unsigned int die, unsigned int plane,
		unsigned int erase_count_before, unsigned int erase_count_after)
	{
		const std::size_t before = BinIndex(channel, chip, die, plane, erase_count_before);
		if (before != (std::size_t)-1 && bins_[before] > 0) {
			bins_[before]--;
		}
		const std::size_t after = BinIndex(channel, chip, die, plane, erase_count_after);
		if (after != (std::size_t)-1) {
			bins_[after]++;
		}
	}

	unsigned int BlockEraseHistogram::BlocksWithEraseCount(unsigned int channel, unsigned int chip,
		unsigned int die, unsigned int plane, unsigned int erase_count) const
	{
		const std::size_t index = BinIndex(channel, chip, die, plane, erase_count);
		return index == (std::size_t)-1 ? 0u : bins_[index];
	}

	// Back to the initial state, member for member: this is the body the old
	// class-static Stats::InitStats ran, now touching one device only.
	void DeviceStats::Reset()
	{
        IssuedSingleReadCMD = 0; IssuedCopybackReadCMD = 0; IssuedInterleaveReadCMD = 0; IssuedMultiplaneReadCMD = 0; IssuedMultiplaneCopybackReadCMD = 0;
        IssuedUserIOReadTransaction = 0; IssuedMappingReadTransaction = 0; IssuedGCReadTransaction = 0;
		IssuedSingleProgramCMD = 0; IssuedInterleaveProgramCMD = 0; IssuedMultiplaneProgramCMD = 0; IssuedMultiplaneCopybackProgramCMD = 0; IssuedInterleaveMultiplaneProgramCMD = 0; IssuedSuspendProgramCMD = 0; IssuedCopybackProgramCMD = 0;
		IssuedSinglePlaneOneShotProgramCMD = 0; IssuedMultiplaneOneShotProgramCMD = 0;
        IssuedUserIOProgramTransaction = 0; IssuedMappingProgramTransaction = 0; IssuedGCProgramTransaction = 0;
        IssuedEraseCMD = 0; IssuedInterleaveEraseCMD = 0; IssuedMultiplaneEraseCMD = 0; IssuedInterleaveMultiplaneEraseCMD = 0;
		IssuedSuspendEraseCMD = 0;
		Total_flash_reads_for_mapping = 0; Total_flash_writes_for_mapping = 0; 
		CMT_hits = 0; readTR_CMT_hits = 0; writeTR_CMT_hits = 0;
		CMT_miss = 0; readTR_CMT_miss = 0; writeTR_CMT_miss = 0;
		total_CMT_queries = 0; total_readTR_CMT_queries = 0; total_writeTR_CMT_queries = 0;

		Total_gc_executions = 0;  Total_page_movements_for_gc = 0;
		Total_wl_executions = 0;  Total_page_movements_for_wl = 0;

		Total_pslc_host_writes = 0;
		Total_pslc_native_bypass_writes = 0;
		Total_foldback_victims = 0;
		Total_foldback_pages_read = 0;
		Total_foldback_pages_written = 0;
		Total_pslc_blocks_reclaimed = 0;
		Total_pslc_erase_count = 0;
		Total_foldback_reservation_denied = 0;
		Max_pslc_occupancy_percent = 0;
		Max_foldback_pages_in_flight = 0;
		Current_foldback_pages_in_flight = 0;

		for (uint16_t h = 0; h < FDPPlacementIdentifierType::HANDLE_COUNT; h++) {
			GC_page_copies_per_ruh[h] = 0;
		}
		GC_page_copies_with_no_ruh = 0;
		GC_page_copies_with_unknown_ruh = 0;

		for (stream_id_type stream_id = 0; stream_id < MAX_SUPPORT_STREAMS; stream_id++) {
			Total_flash_reads_for_mapping_per_stream[stream_id] = 0;
			Total_flash_writes_for_mapping_per_stream[stream_id] = 0;
			CMT_hits_per_stream[stream_id] = 0; readTR_CMT_hits_per_stream[stream_id] = 0; writeTR_CMT_hits_per_stream[stream_id] = 0;
			CMT_miss_per_stream[stream_id] = 0; readTR_CMT_miss_per_stream[stream_id] = 0;  writeTR_CMT_miss_per_stream[stream_id] = 0;
			total_CMT_queries_per_stream[stream_id] = 0; total_readTR_CMT_queries_per_stream[stream_id] = 0; total_writeTR_CMT_queries_per_stream[stream_id] = 0;
			Total_gc_executions_per_stream[stream_id] = 0;
			Total_gc_page_movements_per_stream[stream_id] = 0;
			Total_wl_executions_per_stream[stream_id] = 0;
			Total_wl_page_movements_per_stream[stream_id] = 0;
		}
	}

	void DeviceStats::RecordGcPageCopy(uint16_t reclaim_unit_handle)
	{
		Total_page_movements_for_gc++;
		/* A block that never went through an FDP write frontier keeps
		 * FDPPlacementIdentifierType::INVALID_VALUE, which is not a handle and must not be
		 * filed as one.  Every block in a MULTI_STREAM or ZNS configuration is in this
		 * state, so this branch is the whole statistic there, and saying so is the point:
		 * the original implementation tested `handle < 16` and dropped these silently,
		 * which reported an empty per-handle breakdown for a run that copied thousands of
		 * pages. */
		if (reclaim_unit_handle == FDPPlacementIdentifierType::INVALID_VALUE) {
			GC_page_copies_with_no_ruh++;
			return;
		}
		if (reclaim_unit_handle >= FDPPlacementIdentifierType::HANDLE_COUNT) {
			GC_page_copies_with_unknown_ruh++;
			return;
		}
		GC_page_copies_per_ruh[reclaim_unit_handle]++;
	}

	void DeviceStats::RecordFoldbackPageCopyIssued()
	{
		Total_foldback_pages_read++;
		Current_foldback_pages_in_flight++;
		if (Current_foldback_pages_in_flight > Max_foldback_pages_in_flight) {
			Max_foldback_pages_in_flight = Current_foldback_pages_in_flight;
		}
	}
}
