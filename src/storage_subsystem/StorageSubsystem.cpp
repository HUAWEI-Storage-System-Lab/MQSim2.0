#include "StorageSubsystem.h"

StorageSubsystem::StorageSubsystem(sim_object_id_type simulationId) : MQSimEngine::SimObject(simulationId), _hostInterface(nullptr)
{
}

StorageSubsystem::~StorageSubsystem()
{
	ReleaseHostInterface();
}

void StorageSubsystem::ReleaseHostInterface() noexcept
{
	delete _hostInterface;
	_hostInterface = nullptr;
}
