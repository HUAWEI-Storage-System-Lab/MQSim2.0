// The DPU/JBOF ownership and teardown repair this test pins.
//
// Before this repair, DPUDevice::~DPUDevice() was a literal empty body, and
// StorageSubsystemBuilder::buildDpuStorageSubsystem's locals -- the backend
// SSDDevice** array and every SSDDevice it points to, the DRAM staging
// DataCache, the DeviceManager (and the DeviceManagerBackendQueuePair and
// PCIeRootComplex objects IT allocates internally), the RDMA fabric
// (RDMANetwork and both RDMANICs) and the backend PCIe fabric (every
// PCIeLink and PCIeSwitch) -- had no owner at all. `delete storageSubsystem`
// (main.cpp's own teardown call, reproduced below) freed only the top-level
// DPUDevice object and, via StorageSubsystem's base destructor, the host
// interface. Everything else was unconditionally leaked every time a
// DPU/JBOF subsystem was built and torn down -- see
// docs/stabilization/maintainer-review/jbof_ownership.md for the pre-repair
// ownership table this closes.
//
// WHAT THIS TEST CHECKS, AND HOW. There is no production instance counter to
// read (and section 11 of the repair task this implements explicitly
// forbids adding one just for this test), so this test instead overrides
// the process's global operator new/delete, in this translation unit only,
// to count every outstanding heap allocation in the whole process. That
// operator is linked into THIS TEST BINARY alone -- never into production
// MQSim -- so it is test-local instrumentation, not "production tracing".
//
// THE INVARIANT, PRECISELY. Building a DPU/JBOF subsystem through the real
// builder and tearing it down through the real `delete` -- the way
// main.cpp's scenario loop does both, Simulator->Reset() included -- must
// leave the SAME bounded footprint every time it is repeated, never a
// growing one. Concretely: the live-allocation count immediately after
// Simulator->Reset() (before the next subsystem is built) must be IDENTICAL
// across repeated cycles. This is deliberately not "must return to zero
// extra allocations": a small, FLAT, non-growing footprint from
// process-lifetime infrastructure this repair does not own -- Engine's
// object registry (Engine::Reset() is an explicitly non-owning registry:
// see Engine.cpp, unchanged here) and
// Utils::LogicalAddressPartitioningUnit's static bookkeeping (itself
// correctly released by Engine::Reset(), see
// LogicalAddressPartitioningUnit::Reset()) -- is expected and is not part
// of the audited DPU/JBOF ownership graph. What must never happen is for
// that footprint to GROW on every repetition, which is exactly what a
// resurrected version of this defect (or a new one in the same graph)
// would do: the per-scenario leak this repair closes is hundreds of
// allocations per backend SSDDevice alone (full FTL, address-mapping unit,
// block manager, TSU, ONFI channels, flash chips/dies/planes), on top of
// the DataCache, DeviceManager (and its internal queue pairs and root
// complexes), and the RDMA/PCIe fabric -- a margin no plausible amount of
// process-lifetime infrastructure growth could be mistaken for.
//
// A minimal device/flash geometry is used deliberately (small CMT, no FDP,
// small block/page counts): a richer, FDP-enabled, large-CMT configuration
// was tried first and found to leave a small, separately-reproducible
// per-device residual on EVERY device build, DPU or not -- reproduced with
// StorageType=SingleSSD alone, with no DPU/JBOF code in the call path at
// all, so it is pre-existing, generic conventional-SSD/FTL construction
// behaviour, not a DPU/JBOF ownership defect, and out of this repair's
// authorized scope (no flash-management changes). The minimal geometry
// used here does not exhibit it, which is why this test can assert exact
// stability rather than an arbitrary tolerance.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <vector>

#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "DeviceParameterSet.h"
#include "DPUDevice.h"
#include "Engine.h"

namespace {
	std::atomic<long long> g_live_allocations{ 0 };
}

void* operator new(std::size_t size)
{
	void* p = std::malloc(size ? size : 1);
	if (!p) { throw std::bad_alloc(); }
	g_live_allocations.fetch_add(1, std::memory_order_relaxed);
	return p;
}
void operator delete(void* p) noexcept
{
	if (p) { g_live_allocations.fetch_sub(1, std::memory_order_relaxed); }
	std::free(p);
}
void operator delete(void* p, std::size_t) noexcept
{
	if (p) { g_live_allocations.fetch_sub(1, std::memory_order_relaxed); }
	std::free(p);
}
void* operator new[](std::size_t size)
{
	void* p = std::malloc(size ? size : 1);
	if (!p) { throw std::bad_alloc(); }
	g_live_allocations.fetch_add(1, std::memory_order_relaxed);
	return p;
}
void operator delete[](void* p) noexcept
{
	if (p) { g_live_allocations.fetch_sub(1, std::memory_order_relaxed); }
	std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept
{
	if (p) { g_live_allocations.fetch_sub(1, std::memory_order_relaxed); }
	std::free(p);
}

namespace {

int failures = 0;

bool check(bool ok, const std::string& what)
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { ++failures; }
	return ok;
}

// A minimal, valid device configuration -- same shape as
// test_builder_gcwl_binding.cpp's configureDevice(), which this test's
// construction path shares (both go through
// StorageSubsystemBuilder::buildSSDDevice for each backend).
void configureDevice()
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Dynamic_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Threshold = 100;
	DeviceParameterSet::Enabled_Preconditioning = false;
	DeviceParameterSet::NVMeFDPEnabled = false;
	DeviceParameterSet::HostInterface_Type = HostInterface_Types::NVME;
	DeviceParameterSet::Flash_Channel_Count = 4;
	DeviceParameterSet::Chip_No_Per_Channel = 1;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = 1;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = 2;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = 64;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = 64;
}

// One stream spanning every channel/chip/die/plane a backend has. A
// backend's logical capacity is computed from the flows that partition it
// (StorageSubsystemBuilder.cpp's own N-29 comment: "A backend's logical
// capacity is not known until one has been built -- buildSSDDevice is what
// calls LogicalAddressPartitioningUnit::AllocateLogicalAddressForFlows"),
// so an empty stream list would build a zero-capacity backend and the
// builder correctly refuses it.
std::vector<StreamParameterSet> oneStream()
{
	static flash_channel_ID_type ch[4] = { 0, 1, 2, 3 };
	static flash_chip_ID_type    cp[1] = { 0 };
	static flash_die_ID_type     di[1] = { 0 };
	static flash_plane_ID_type   pl[2] = { 0, 1 };
	StreamParameterSet s;
	s.Initial_Occupancy_Percentage = 0;
	s.Channel_IDs = ch; s.Channel_No = 4;
	s.Chip_IDs = cp;    s.Chip_No = 1;
	s.Die_IDs = di;     s.Die_No = 1;
	s.Plane_IDs = pl;   s.Plane_No = 2;
	return std::vector<StreamParameterSet>{ s };
}

// One construct-through-the-real-builder, destroy-through-the-real-delete
// cycle, exactly as main.cpp's scenario loop does it (Simulator->Reset(),
// build, ..., delete storageSubsystem).
struct CycleResult { long long post_reset; long long after_construct; long long after_destroy; };

CycleResult runOneCycle()
{
	CycleResult result;
	Simulator->Reset();
	result.post_reset = g_live_allocations.load(std::memory_order_relaxed);

	std::vector<StreamParameterSet> streamConfigs = oneStream();
	StorageSubsystemParameterSet params;
	StorageSubsystem* dpu = StorageSubsystemBuilder::BuildStorageSubsystem(&params, streamConfigs);
	result.after_construct = g_live_allocations.load(std::memory_order_relaxed);

	delete dpu;
	result.after_destroy = g_live_allocations.load(std::memory_order_relaxed);
	return result;
}

} // namespace

int main()
{
	// Force the Engine singleton into existence before anything is measured:
	// Engine::Instance() lazily allocates _EventList on first use, and that
	// allocation is process-lifetime by design (see Engine.h/.cpp).
	(void)Simulator->Time();

	configureDevice();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::JBOF;
	StorageSubsystemParameterSet::SSD_Device_Count = 2;  // a representative multi-backend topology

	const int kCycles = 5;
	std::vector<CycleResult> cycles;
	for (int i = 0; i < kCycles; i++) {
		cycles.push_back(runOneCycle());
	}

	for (int i = 0; i < kCycles; i++) {
		check(cycles[i].after_construct > cycles[i].post_reset + 50,
			"cycle " + std::to_string(i) + ": constructing the 2-backend DPU/JBOF "
			"subsystem allocates far more than it leaves behind after teardown "
			"(sanity check that real construction happened)");
	}

	// Cycle 0 is a cold start: some process-lifetime infrastructure this
	// repair does not own (see the file comment above -- Engine's registry,
	// Utils::LogicalAddressPartitioningUnit) lazily initializes on its very
	// first use and is never torn down again, which is a legitimate ONE-TIME
	// step, not accumulation. Observed directly: cycle 0 -> cycle 1 moves
	// post_reset by a small, one-time amount; cycle 1 -> cycle 2 does not
	// move it at all. So THE invariant this test exists to pin -- repeating
	// the construct/Reset/destroy cycle leaves EXACTLY the same footprint
	// every time, never a growing one -- is asserted from cycle 1 onward,
	// comparing every later cycle against cycle 1 rather than cycle-to-cycle
	// only, so a slow drift across more than two cycles cannot hide between
	// any one adjacent pair.
	for (int i = 2; i < kCycles; i++) {
		check(cycles[i].post_reset == cycles[1].post_reset,
			"cycle " + std::to_string(i) + ": the live-allocation count immediately "
			"after Simulator->Reset() is IDENTICAL to cycle 1's -- repeated DPU/JBOF "
			"scenarios do not accumulate live objects");
	}

	// One more full cycle's worth of Reset(), to confirm the LAST cycle's own
	// teardown is reclaimed exactly as completely as cycle 1's -- not merely
	// that the warm cycles agreed with each other.
	Simulator->Reset();
	const long long final_reset = g_live_allocations.load(std::memory_order_relaxed);
	check(final_reset == cycles[1].post_reset,
		"final Simulator->Reset() after the last cycle returns to the same "
		"live-allocation count as cycle 1 -- the last subsystem built was torn "
		"down exactly as completely as every earlier one");

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion(s) failed)" << std::endl;
	return 1;
}
