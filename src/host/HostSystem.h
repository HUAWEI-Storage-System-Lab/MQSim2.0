#ifndef HOSTSYSTEM_H
#define HOSTSYSTEM_H

#include <vector>
#include "../sim/SimObject.h"
#include "../sim/SimReporter.h"
#include "../sim/Engine.h"
#include "../communication/PCIeRootComplex.h"
#include "../communication/PCIeLink.h"
#include "../communication/PCIeSwitch.h"
#include "../communication/PCIeMessage.h"
#include "../communication/RDMANIC.h"
#include "../host/HostIORequest.h"
#include "../ssd/HostInterfaceBase.h"
#include "../storage_subsystem/StorageSubsystem.h"
#include "../storage_subsystem/StreamParameterSet.h"
#include "../utils/WorkloadStatistics.h"
#include "IOFlows/IOFlowBase.h"
#include "HostParameterSet.h"

using namespace Communication_Components;

class HostSystem : public MQSimEngine::SimObject, public MQSimEngine::SimReporter,
                    public MQSimEngine::HostIOTelemetryProvider
{
public:
	HostSystem(
		HostParameterSet* parameters,
		bool preconditioning_required,
		StorageSubsystem* storageSubsystem,
		ConsolePrint* consolePrintTool);
	~HostSystem();
	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;
	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;

	void AttachStorageSubsystem(StorageSubsystem* ssd_device);
	const std::vector<Host_Components::IOFlowBase*> GetIoFlows();

	/* MQSimEngine::HostIOTelemetryProvider. Sums every
	 * registered IOFlow's own GetGeneratedRequestCount()/
	 * GetServicedRequestCount() -- already correctly scoped to logical
	 * host requests (see Engine.h's own comment on why this aggregation
	 * lives here, behind a pure interface, rather than inside Engine
	 * itself). Returns false (available=false, both counts left at the
	 * caller's own zero-initialized values) only if IO_flows is empty --
	 * a configuration with no host workload wired at all -- so the
	 * telemetry snapshot reports "unavailable" rather than a fabricated
	 * zero for that case. */
	bool GetAggregateHostIOCounts(unsigned long long& submitted, unsigned long long& completed) const override;
private:
	PCIeRootComplex* PCIe_root_complex;
	PCIeLink* Link;
	PCIeSwitch* PCIe_switch;
	RDMANIC* rdma_nic_;
	Host_Components::SATAHBA* SATA_hba;
	std::vector<Host_Components::IOFlowBase*> IO_flows;
	StorageSubsystem* storageSubsystem;
	std::vector<Utils::WorkloadStatistics*> getWorkloadsStatistics();
	bool preconditioning_required;
};

#endif // !HOSTSYSTEM_H
