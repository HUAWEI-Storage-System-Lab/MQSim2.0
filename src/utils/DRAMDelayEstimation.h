#ifndef DRAM_DELAY_ESTIMATION_H
#define DRAM_DELAY_ESTIMATION_H

#include "../sim/Sim_Defs.h"

namespace Utils
{
	/// Estimates DRAM access latency for a given transfer size.
	/// Uses a row-buffer-aware model: single-row access vs multi-row with tRP (row precharge).
	/// dram_burst_transfer_time_ddr: transfer time of two bursts (DDR) in ns, typically ONE_SECOND / (dram_data_rate_MT_per_sec * 1000000)
	inline sim_time_type EstimateDramAccessTime(
		unsigned int memory_access_size_in_byte,
		unsigned int dram_row_size,
		unsigned int dram_burst_size_in_bytes,
		double dram_burst_transfer_time_ddr,
		sim_time_type tRCD, sim_time_type tCL, sim_time_type tRP)
	{
		if (memory_access_size_in_byte <= dram_row_size) {
			return (sim_time_type)(tRCD + tCL + sim_time_type((double)(memory_access_size_in_byte / dram_burst_size_in_bytes / 2) * dram_burst_transfer_time_ddr));
		}
		else {
			return (sim_time_type)((tRCD + tCL + (sim_time_type)((double)(dram_row_size / dram_burst_size_in_bytes / 2 * dram_burst_transfer_time_ddr) + tRP) * (double)(memory_access_size_in_byte / dram_row_size / 2)) + tRCD + tCL + (sim_time_type)((double)(memory_access_size_in_byte % dram_row_size) / ((double)dram_burst_size_in_bytes * dram_burst_transfer_time_ddr)));
		}
	}

	/// Overload that computes dram_burst_transfer_time_ddr from dram_data_rate (MT/s).
	inline sim_time_type EstimateDramAccessTime(
		unsigned int memory_access_size_in_byte,
		unsigned int dram_row_size,
		unsigned int dram_burst_size_in_bytes,
		unsigned int dram_data_rate_MT_per_sec,
		sim_time_type tRCD, sim_time_type tCL, sim_time_type tRP)
	{
		double dram_burst_transfer_time_ddr = (double)ONE_SECOND / (dram_data_rate_MT_per_sec * 1000 * 1000);
		return EstimateDramAccessTime(memory_access_size_in_byte, dram_row_size, dram_burst_size_in_bytes,
			dram_burst_transfer_time_ddr, tRCD, tCL, tRP);
	}
}

#endif // !DRAM_DELAY_ESTIMATION_H
