#ifndef STORAGESUBSYSTEMBUILDER_H
#define STORAGESUBSYSTEMBUILDER_H

#include <vector>
#include "../ssd/SSDDevice.h"
#include "../split_ftl/DPUDevice.h"
#include "StorageSubsystemParameterSet.h"
#include "StorageSubsystem.h"
#include "StreamParameterSet.h"

class StorageSubsystemBuilder
{
public:
	static StorageSubsystem* BuildStorageSubsystem(StorageSubsystemParameterSet* parameters, std::vector<StreamParameterSet> streamConfigs);
private:
	/* `single_input_stream` dimensions the DEVICE for exactly one registered input
	 * stream owning the whole device, whatever the host's flow count.  It is what a
	 * backend SSD behind a DPU is: buildJbofOrSplitFtl registers one stream on it and
	 * every request reaching it is stamped local stream id 0.  `streamConfigs` stays
	 * the HOST's flow list either way -- the process-wide host address view is built
	 * from it unchanged -- so host flow identity is untouched. */
	/* `seed_cursor`: Construction-LOCAL seed-allocation
	 * state, owned by the BuildStorageSubsystem call that is in progress --
	 * never DeviceParameterSet::Seed itself. Threaded by reference through
	 * every device/component this construction seeds, so "each device
	 * differs" (the pre-existing, intentional per-construction behaviour)
	 * is preserved exactly, while the CONFIGURED seed the caller set is never
	 * mutated by any construction. See BuildStorageSubsystem's own comment. */
	static SSDDevice* buildSSDDevice(DeviceParameterSet parameters, std::vector<StreamParameterSet> streamConfigs, sim_object_id_type simulationId, int& seed_cursor, bool single_input_stream = false);
	/* Which placement policy the shared DPU request engine is given.  This is the
	 * ONLY thing that differs between the external `JBOF` and `SplitFTLSimple`
	 * configuration names -- there is one physical construction path. */
	enum class DpuPolicyKind { JBOF, SPLITFTL_SIMPLE };
	static SplitFTLComponents::DPUDevice* buildDpuStorageSubsystem(StorageSubsystemParameterSet parameters,
		std::vector<StreamParameterSet> streamConfigs, DpuPolicyKind policy_kind, int& seed_cursor);
};

#endif //!STORAGESUBSYSTEMBUILDER_H
