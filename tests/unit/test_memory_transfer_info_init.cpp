// Focused compile-only test: MemoryTransferInfo default initialization.
//
// The device-level data cache allocates MemoryTransferInfo with a plain
// `new MemoryTransferInfo`, which default-initializes the object.  If the
// members carry no default member initializers, that leaves all four of them
// indeterminate, and the garbage is then carried into cache transfer
// bookkeeping and into the event payload handed back to the cache manager.
//
// The check runs entirely during constant evaluation.  Reading an
// uninitialized object in a constant expression is a diagnosable error rather
// than undefined behaviour, so this test detects the defect without any
// program ever reading an indeterminate value at run time.
//
// Two details are load-bearing and must not be "tidied":
//   * the object is declared braceless, so it is default-initialized.  Writing
//     `MemoryTransferInfo info{};` would value-initialize it, zeroing every
//     member regardless of whether the declaration provides initializers, and
//     the test would then assert nothing at all.
//   * the checks live inside a constexpr function invoked from static_assert,
//     which is what forces the reads to be evaluated at compile time.

#include "DataCacheFlash.h"

namespace
{
	constexpr bool MemoryTransferInfoIsDefaultInitialized()
	{
		SSD_Components::MemoryTransferInfo info;

		return info.Size_in_bytes == 0u
			&& info.Related_request == nullptr
			&& info.next_event_type
				== SSD_Components::Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_CACHE_FINISHED
			&& info.Stream_id == 0
			&& info.IsSramTransfer == false;
	}

	static_assert(MemoryTransferInfoIsDefaultInitialized(),
	              "MemoryTransferInfo must default-initialize every member so that a "
	              "plain `new MemoryTransferInfo` cannot publish indeterminate values");
}
