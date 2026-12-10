#include "../sim/Engine.h"
#include "HostSystem.h"
#include "../communication/CommunicationDefinitions.h"
#include "../ssd/DeviceParameterSet.h"
#include "../ssd/HostInterfaceBase.h"
#include "../ssd/HostInterfaceNVMe.h"
#include "../ssd/HostInterfaceSATA.h"
#include "../communication/CommunicationDefinitions.h"
#include "../communication/PCIeRootComplex.h"
#include "IOFlows/IOFlowSynthetic.h"
#include "IOFlows/IOFlowMultiProducerSynthetic.h"
#include "IOFlows/IOFlowZNS.h"
#include "IOFlows/IOFlowKVSession.h"
#include "IOFlows/IOFlowKvGen.h"
#include "IOFlows/IOFlowMoe.h"
#include "IOFlows/IOFlowTraceBased.h"
#include "../utils/StringTools.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../split_ftl/DPUDevice.h"
#include "../split_ftl/DPUHostInterface.h"
#include "../split_ftl/DeviceManager.h"
#include "../ssd/SSDDevice.h"
#include "../ssd/FTL.h"
#include "../ssd/ZoneManager.h"
#include "SATAHBA.h"

HostSystem::HostSystem(
	HostParameterSet* parameters,
	bool preconditioning_required,
	StorageSubsystem* storageSubsystem,
	ConsolePrint* consolePrintTool)
	: MQSimEngine::SimObject("Host"),
	  storageSubsystem(storageSubsystem),
	  preconditioning_required(preconditioning_required)
{
	Simulator->AddObject(this);
	// Register as Engine's one optional host I/O
	// telemetry provider -- see HostIOTelemetryProvider's own comment in
	// Engine.h. At most one HostSystem exists per simulation run, so this
	// mirrors AddObject(this) immediately above: both are "this run's one
	// host, now known to the engine" registrations, done together.
	Simulator->RegisterHostIOTelemetryProvider(this);

	SSD_Components::HostInterfaceBase* storageHostInterface = storageSubsystem->GetHostInterface();
	HostInterface_Types interface_type = (storageHostInterface != nullptr) ? storageHostInterface->GetType() : HostInterface_Types::NVME;

	//Create the main components of the host system
	this->SATA_hba = nullptr;
	this->rdma_nic_ = nullptr;
	this->Link = new PCIeLink(this->ID() + ".PCIeLink", nullptr, nullptr, parameters->PCIe_Lane_Bandwidth, parameters->PCIe_Lane_Count,
		DeviceParameterSet::Host_PCIe_Propagation_Delay);

	// PCIeRootComplex needs host nodes (IO flows) - we pass empty vector initially, set after creating flows
	std::vector<Communication_Components::PCIeNode*> emptyHostNodes;
	this->PCIe_root_complex = new PCIeRootComplex(this->Link, interface_type, emptyHostNodes);
	this->Link->SetRootComplex(this->PCIe_root_complex);

	/* A5.4 P4-1 (A1 F-2).  THE HBA MUST EXIST BEFORE ANY FLOW IS CONSTRUCTED.
	 *
	 * Every flow constructor below is handed `this->SATA_hba` BY VALUE, so each flow's
	 * own `sata_hba` member is a COPY of whatever that pointer held at the instant the
	 * flow was built.  The real SATAHBA used to be constructed AFTER the entire flow
	 * loop, so every SATA flow's copy was permanently the initializer above -- null --
	 * and SATA submission dereferenced it.  Measured (A1): Synthetic and MoE both
	 * SIGSEGV'd, exit 139, before a single command reached the device.
	 *
	 * Constructing it here is safe: SATAHBA's constructor only needs ncq_size (a fixed
	 * constant, not derived from flow geometry), SATA_Processing_Delay, and
	 * this->PCIe_root_complex -- already built two lines above -- and it stores the
	 * `&this->IO_flows` POINTER rather than iterating the vector's contents, so
	 * IO_flows being empty at this instant is not read anywhere in its constructor.
	 * SetHostNodes() still runs at the end, once SATA_hba is known on the SATA branch
	 * and once this->IO_flows is fully populated on the NVMe branch, so the end of this
	 * function is otherwise unchanged. */
	if (interface_type == HostInterface_Types::SATA) {
		/* A5.4 P4-1, the second half.  32 was a hardcoded placeholder matching no
		 * configuration field at all: the device's own NCQ depth comes from
		 * <IO_Queue_Depth> (DeviceParameterSet::IO_Queue_Depth, the same field NVMe
		 * reads), and HostInterfaceSATA::GetNcqDepth() already exposes it -- it was
		 * simply never called.  With the two sides disagreeing (65535 on the device
		 * against 32 here, or 16 against 32 the other way), the device computes SQE
		 * addresses from ITS depth while this HBA's request_queue_in_memory is sized
		 * to a DIFFERENT one: measured, a Synthetic SATA run reached "SATA HBA:
		 * Request to access an NCQ entry that does not exist" and a MoE SATA run
		 * segfaulted, both only once A1 F-2's null-pointer crash stopped masking
		 * them.  storageHostInterface is guaranteed non-null and of type SATA here,
		 * since interface_type can only be SATA when GetType() already returned it. */
		uint16_t sata_ncq_size = 32;
		SSD_Components::HostInterfaceSATA* sata_hi =
			dynamic_cast<SSD_Components::HostInterfaceSATA*>(storageHostInterface);
		if (sata_hi) {
			sata_ncq_size = sata_hi->GetNcqDepth();
		}
		this->SATA_hba = new Host_Components::SATAHBA(
			this->ID() + ".SATAHBA",
			sata_ncq_size,
			parameters->SATA_Processing_Delay,
			this->PCIe_root_complex,
			&this->IO_flows);
		Simulator->AddObject(this->SATA_hba);
		this->SATA_hba->SetIoFlows(&this->IO_flows);
		this->SATA_hba->SetRootComplex(this->PCIe_root_complex);
	}

	// PCIeSwitch needs device nodes - for SSD: HostInterface as PCIeNode; for DPU: empty (RDMA NIC attached in AttachStorageSubsystem)
	bool is_split_ftl = (dynamic_cast<SplitFTLComponents::DPUDevice*>(storageSubsystem) != nullptr);
	std::vector<Communication_Components::PCIeNode*> pcieDeviceNodes;
	if (storageHostInterface != nullptr && !is_split_ftl) {
		pcieDeviceNodes.push_back(static_cast<Communication_Components::PCIeNode*>(storageHostInterface));
	}
	this->PCIe_switch = new PCIeSwitch(this->Link, pcieDeviceNodes);
	this->Link->SetPcieSwitch(this->PCIe_switch);
	Simulator->AddObject(this->Link);

	SSDDevice* ssd_device = nullptr;
	if (!is_split_ftl) {
		ssd_device = dynamic_cast<SSDDevice*>(storageSubsystem);
	}
	const bool host_targets_zns_ssd = (ssd_device != nullptr && ssd_device->ZNS_Config != nullptr);
	const bool host_targets_non_zns_ssd = is_split_ftl || (ssd_device != nullptr && ssd_device->ZNS_Config == nullptr);

	//Create IO flows

	uint16_t nvme_sq_size = is_split_ftl ? (uint16_t)1024 : 64;
	uint16_t nvme_cq_size = is_split_ftl ? (uint16_t)1024 : 64;
	if (!is_split_ftl && storageHostInterface != nullptr) {
		SSD_Components::HostInterfaceNVMe* nvme_hi = dynamic_cast<SSD_Components::HostInterfaceNVMe*>(storageHostInterface);
		if (nvme_hi) {
			nvme_sq_size = nvme_hi->GetSubmissionQueueDepth();
			nvme_cq_size = nvme_hi->GetCompletionQueueDepth();
		}
	}

	for (uint16_t flow_id = 0; flow_id < parameters->IO_Flow_Definitions.size(); flow_id++) {
		Host_Components::IOFlowBase* io_flow = nullptr;
		//No flow should ask for I/O queue id 0, it is reserved for NVMe Admin command queue pair
		//Hence, we use flow_id + 1 (which is equal to 1, 2, ...) as the requested I/O queue id

		switch (parameters->IO_Flow_Definitions[flow_id]->Type) {
			case Flow_Type::SYNTHETIC: {
				if (host_targets_zns_ssd) {
					PRINT_ERROR("ZNS SSD workloads must use <IO_Flow_Parameter_Set_ZNS_Synthetic> (IOFlowParameterSetZNS). "
						"Plain <IO_Flow_Parameter_Set_Synthetic> is for multi-stream / FDP SSD configurations only.");
					throw "Host IO flow configuration is incompatible with ZNS.\n";
				}
				IOFlowParameterSetSynthetic* flow_param = (IOFlowParameterSetSynthetic*)parameters->IO_Flow_Definitions[flow_id];
				if (flow_param->Working_Set_Percentage > 100 || flow_param->Working_Set_Percentage < 1) {
					flow_param->Working_Set_Percentage = 100;
				}
				auto* synth_flow_ptr = new Host_Components::IOFlowSynthetic(
					this->ID() + ".IO_Flow.Synth.No_" + std::to_string(flow_id),
					flow_id,
					Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id),
					Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id),
					((double)flow_param->Working_Set_Percentage / 100.0),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Read_Percentage / double(100.0),
					flow_param->Address_Distribution,
					flow_param->Percentage_of_Hot_Region / double(100.0),
					flow_param->Request_Size_Distribution,
					flow_param->Average_Request_Size,
					flow_param->Variance_Request_Size,
					flow_param->Synthetic_Generator_Type,
					(flow_param->Bandwidth == 0? 0 :NanoSecondCoeff / ((flow_param->Bandwidth / SECTOR_SIZE_IN_BYTE) / flow_param->Average_Request_Size)),
					flow_param->Average_No_of_Reqs_in_Queue,
					flow_param->Generated_Aligned_Addresses,
					flow_param->Address_Alignment_Unit,
					flow_param->Seed, flow_param->Stop_Time,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					flow_param->Total_Requests_To_Generate,
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay);
				io_flow = synth_flow_ptr;
				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::MULTI_PRODUCER_SYNTHETIC: {
				if (host_targets_zns_ssd) {
					PRINT_ERROR("<IO_Flow_Parameter_Set_MultiProducer_Synthetic> is not supported for "
						"ZNS SSD configurations: it is a conventional/FDP multi-stream flow type.");
					throw "Host IO flow configuration is incompatible with ZNS.\n";
				}
				IOFlowParameterSetMultiProducerSynthetic* flow_param =
					(IOFlowParameterSetMultiProducerSynthetic*)parameters->IO_Flow_Definitions[flow_id];
				auto* mp_flow_ptr = new Host_Components::IOFlowMultiProducerSynthetic(
					this->ID() + ".IO_Flow.MultiProducer.No_" + std::to_string(flow_id),
					flow_id,
					Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id),
					Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Synthetic_Generator_Type,
					flow_param->Average_No_of_Reqs_in_Queue,
					flow_param->Stop_Time,
					flow_param->Total_Requests_To_Generate,
					flow_param->Producers,
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay);
				io_flow = mp_flow_ptr;
				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::ZNS_SYNTHETIC: {
				if (host_targets_non_zns_ssd) {
					PRINT_ERROR("<IO_Flow_Parameter_Set_ZNS_Synthetic> is only valid when the SSD device is configured with BlockManagementMode=ZNS.");
					throw "Host IO flow configuration is incompatible with non-ZNS SSD.\n";
				}
				IOFlowParameterSetZNS* flow_param = (IOFlowParameterSetZNS*)parameters->IO_Flow_Definitions[flow_id];
				if (flow_param->Working_Set_Percentage > 100 || flow_param->Working_Set_Percentage < 1) {
					flow_param->Working_Set_Percentage = 100;
				}
				LHA_type zns_start_lsa = Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id);
				LHA_type zns_end_lsa = Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id);
				if (host_targets_zns_ssd) {
					const unsigned int zone_size = ssd_device->ZNS_Config->ZoneSizeSectors();
					zns_start_lsa = static_cast<LHA_type>(flow_param->ZNS_Starting_Zone_Id) * zone_size;
					zns_end_lsa = static_cast<LHA_type>(flow_param->ZNS_Starting_Zone_Id + flow_param->ZNS_Active_Zones) * zone_size;
				}
				auto* zns_flow_ptr = new Host_Components::IOFlowZNS(
					this->ID() + ".IO_Flow.ZNS.No_" + std::to_string(flow_id),
					flow_id,
					zns_start_lsa,
					zns_end_lsa,
					((double)flow_param->Working_Set_Percentage / 100.0),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Read_Percentage / double(100.0),
					flow_param->Address_Distribution,
					flow_param->Percentage_of_Hot_Region / double(100.0),
					flow_param->Request_Size_Distribution,
					flow_param->Average_Request_Size,
					flow_param->Variance_Request_Size,
					flow_param->Synthetic_Generator_Type,
					(flow_param->Bandwidth == 0? 0 :NanoSecondCoeff / ((flow_param->Bandwidth / SECTOR_SIZE_IN_BYTE) / flow_param->Average_Request_Size)),
					flow_param->Average_No_of_Reqs_in_Queue,
					flow_param->Generated_Aligned_Addresses,
					flow_param->Address_Alignment_Unit,
					flow_param->Seed, flow_param->Stop_Time,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					flow_param->Total_Requests_To_Generate,
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay);
				zns_flow_ptr->ApplyParameterSet(*flow_param);
				io_flow = zns_flow_ptr;
				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::TRACE: {
				if (host_targets_zns_ssd) {
					PRINT_ERROR("Trace-based workloads are not supported for ZNS SSD configurations in this build.");
					throw "Host IO flow configuration is incompatible with ZNS.\n";
				}
				IOFlowParameterSetTraceBased * flow_param = (IOFlowParameterSetTraceBased*)parameters->IO_Flow_Definitions[flow_id];
				io_flow = new Host_Components::IOFlowTraceBased(
					this->ID() + ".IO_Flow.Trace." + flow_param->File_Path,
					flow_id,
					Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id),
					Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					flow_param->File_Path,
					flow_param->Time_Unit,
					flow_param->Relay_Count,
					flow_param->Percentage_To_Be_Executed,
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay);

				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::KVGEN: {
				IOFlowParameterSetKvGen* flow_param = (IOFlowParameterSetKvGen*)parameters->IO_Flow_Definitions[flow_id];
				io_flow = new Host_Components::IOFlowKvGen(
					this->ID() + ".IO_Flow.KvGen." + flow_param->Trace,
					flow_id,
					Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id),
					Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay,
					*flow_param);
				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::MOE: {
				IOFlowParameterSetMoe* flow_param = (IOFlowParameterSetMoe*)parameters->IO_Flow_Definitions[flow_id];
				io_flow = new Host_Components::IOFlowMoe(
					this->ID() + ".IO_Flow.Moe." + flow_param->Trace,
					flow_id,
					Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id),
					Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id),
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay,
					*flow_param);
				this->IO_flows.push_back(io_flow);
				break;
			}
			case Flow_Type::KV_SESSION: {
				IOFlowParameterSetKVSession* flow_param = (IOFlowParameterSetKVSession*)parameters->IO_Flow_Definitions[flow_id];
				// Every slot addresses one shared prefix space, so the prefix a logical
				// session reads depends on its id alone and is identical across slots,
				// semantic modes and physical models.  Per-flow partitioning would make
				// the same session read different blocks in different slots.
				const LHA_type kv_range_start = (flow_param->Address_Space_Sector_Count > 0)
					? (LHA_type)flow_param->Address_Space_Start_Sector
					: Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(flow_id);
				const LHA_type kv_range_end = (flow_param->Address_Space_Sector_Count > 0)
					? (LHA_type)(flow_param->Address_Space_Start_Sector + flow_param->Address_Space_Sector_Count - 1)
					: Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(flow_id);
				auto* kv_flow_ptr = new Host_Components::IOFlowKVSession(
					this->ID() + ".IO_Flow.KV.Slot_" + std::to_string(flow_param->Session_Slot_Index),
					flow_id,
					kv_range_start,
					kv_range_end,
					FLOW_ID_TO_Q_ID(flow_id),
					nvme_sq_size,
					nvme_cq_size,
					flow_param->Priority_Class,
					flow_param->Stream_Details.Initial_Occupancy_Percentage / double(100.0),
					flow_param->Session_Slot_Index,
					flow_param->Active_Session_Slots,
					flow_param->Layers_Per_Session,
					flow_param->Requests_Per_Layer,
					flow_param->Request_Size_Sectors,
					flow_param->Max_Outstanding_Requests,
					flow_param->Compute_Interval_Nano_Sec,
					flow_param->First_Wave_Start_Nano_Sec,
					flow_param->Wave_Interval_Nano_Sec,
					flow_param->Wave_Count,
					flow_param->Address_Layout_Seed,
					flow_param->Record_Path_Prefix,
					// The capture is written beside the records, so every closed-loop run
					// yields a replay template without a second path to configure.
					flow_param->Record_Path_Prefix,
					interface_type,
					this->PCIe_root_complex,
					this->SATA_hba,
					parameters->Enable_ResponseTime_Logging,
					parameters->ResponseTime_Logging_Period_Length,
					parameters->Input_file_path + ".IO_Flow.No_" + std::to_string(flow_id) + ".log",
					flow_param->FDPReclaimGroupIdentifier,
					flow_param->FDPPlacementHandle,
					flow_id,
					consolePrintTool,
					flow_param->Stream_Details.Host_Completion_Check_Mode_,
					flow_param->Stream_Details.Host_Completion_Check_Delay,
					flow_param->Stream_Details.Host_Request_Submission_Delay);
				io_flow = kv_flow_ptr;
				this->IO_flows.push_back(io_flow);
				break;
			}
			default:
				throw "The specified IO flow type is not supported.\n";
		}
		Simulator->AddObject(io_flow);
	}
	/* One switch, applied to every flow whichever type it is, rather than repeated in
	 * each of the six construction arms where it would be easy to miss one. The flow
	 * holds the flag itself; nothing reads the host parameter set at completion time. */
	for (auto* flow : this->IO_flows) {
		flow->EnablePerRequestLogging(HostParameterSet::Enable_PerRequest_Logging);
	}
	if (interface_type == HostInterface_Types::SATA) {
		this->PCIe_root_complex->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{static_cast<Communication_Components::PCIeNode*>(this->SATA_hba)});
	} else {
		this->PCIe_root_complex->SetHostNodes(std::vector<Communication_Components::PCIeNode*>(this->IO_flows.begin(), this->IO_flows.end()));
	}
}

HostSystem::~HostSystem()
{
	// Defensively clear the registration before this
	// object (and its own IO_flows, which GetAggregateHostIOCounts below
	// reads) is gone -- Engine::Reset() already clears it too, but a
	// HostSystem destroyed WITHOUT an intervening Reset() (e.g. one scope
	// simply ending) must not leave Engine holding a dangling provider
	// pointer into a destroyed object.
	Simulator->ClearHostIOTelemetryProvider();
	delete this->Link;
	delete this->PCIe_root_complex;
	delete this->PCIe_switch;
	delete this->SATA_hba;
	if (this->rdma_nic_) {
		// The RDMANIC is owned by the simulator, so we don't delete it here.
	}

	for (uint16_t flow_id = 0; flow_id < this->IO_flows.size(); flow_id++) {
		delete this->IO_flows[flow_id];
		this->IO_flows[flow_id] = nullptr;
	}
	this->IO_flows.clear();
}

void HostSystem::AttachStorageSubsystem(StorageSubsystem* storageSubsystem)
{
	auto* dpu_device = dynamic_cast<SplitFTLComponents::DPUDevice*>(storageSubsystem);
	if (dpu_device) {
		// SplitFTL DPU connection via RDMA - attach Host RDMA NIC to the PCIe switch
		auto* host_nic = static_cast<Communication_Components::RDMANIC*>(Simulator->GetObject("Host.RDMANIC"));
		if (host_nic) {
			this->rdma_nic_ = host_nic;
			this->PCIe_switch->AttachPcieNodes(std::vector<Communication_Components::PCIeNode*>{this->rdma_nic_});
			this->rdma_nic_->AttachToPcieSwitch(this->PCIe_switch);
		} else {
			PRINT_ERROR("Host RDMA NIC not found for SplitFTL connection!")
		}
	} else {
		// Conventional SSD connection - switch already has the HostInterface from constructor
		storageSubsystem->AttachToHost(this->PCIe_switch);
	}
	this->storageSubsystem = storageSubsystem;

	auto* ssd_device = dynamic_cast<SSDDevice*>(storageSubsystem);
	if (ssd_device && ssd_device->Zone_Manager) {
		for (auto& flow : this->IO_flows) {
			auto* zns_flow = dynamic_cast<Host_Components::IOFlowZNS*>(flow);
			if (zns_flow) {
				zns_flow->SetZoneManager(ssd_device->Zone_Manager.get());
			}
		}
	}

	/* Stage B2 physical-quiescence barrier wiring, mirroring the ZNS
	 * SetZoneManager pattern just above: only now, after both this flow and
	 * the device exist, can the flow be handed a pointer into it. Harmless
	 * to set on a flow with every producer at the default Phase 0 -- the
	 * barrier stays inert and this pointer is never dereferenced. */
	if (ssd_device != nullptr) {
		auto* ftl = dynamic_cast<SSD_Components::FTL*>(ssd_device->GetFirmware());
		if (ftl != nullptr) {
			for (auto& flow : this->IO_flows) {
				auto* mp_flow = dynamic_cast<Host_Components::IOFlowMultiProducerSynthetic*>(flow);
				if (mp_flow) {
					mp_flow->SetFtlForPhaseBarrier(ftl, ssd_device->Cache_manager.get());
				}
				/* P2-R3.4d.4: same wiring, for IOFlowZNS's own scripted-write
				 * physical-quiescence barrier (Zone_Mgmt_Script_Physical_Writes). */
				auto* zns_flow_barrier = dynamic_cast<Host_Components::IOFlowZNS*>(flow);
				if (zns_flow_barrier) {
					zns_flow_barrier->SetFtlForPhaseBarrier(ftl, ssd_device->Cache_manager.get());
				}
			}
		}
	}
}

const std::vector<Host_Components::IOFlowBase*> HostSystem::GetIoFlows()
{
	return IO_flows;
}

bool HostSystem::GetAggregateHostIOCounts(unsigned long long& submitted, unsigned long long& completed) const
{
	if (IO_flows.empty()) {
		return false;
	}
	submitted = 0;
	completed = 0;
	for (Host_Components::IOFlowBase* flow : IO_flows) {
		submitted += flow->GetGeneratedRequestCount();
		completed += flow->GetServicedRequestCount();
	}
	return true;
}

void HostSystem::StartSimulation()
{
	auto* dpu_host_interface = dynamic_cast<SplitFTLComponents::DPUHostInterface*>(storageSubsystem->GetHostInterface());
	if (dpu_host_interface != nullptr) {
		for (uint16_t flow_cntr = 0; flow_cntr < IO_flows.size(); flow_cntr++) {
			dpu_host_interface->CreateNewStream(
				IO_flows[flow_cntr]->PriorityClass(),
				IO_flows[flow_cntr]->GetStartLsaOnDevice(), IO_flows[flow_cntr]->GetEndLsaAddressOnDevice(),
				IO_flows[flow_cntr]->GetNvmeQueuePairInfo()->Submission_queue_memory_base_address,
				IO_flows[flow_cntr]->GetNvmeQueuePairInfo()->Completion_queue_memory_base_address);
		}
	} else if (storageSubsystem->GetHostInterface()) {
		switch (storageSubsystem->GetHostInterface()->GetType()) {
		case HostInterface_Types::NVME:
			for (uint16_t flow_cntr = 0; flow_cntr < IO_flows.size(); flow_cntr++) {
				((SSD_Components::HostInterfaceNVMe*)storageSubsystem->GetHostInterface())->CreateNewStream(
					IO_flows[flow_cntr]->PriorityClass(),
					IO_flows[flow_cntr]->GetStartLsaOnDevice(), IO_flows[flow_cntr]->GetEndLsaAddressOnDevice(),
					IO_flows[flow_cntr]->GetNvmeQueuePairInfo()->Submission_queue_memory_base_address, IO_flows[flow_cntr]->GetNvmeQueuePairInfo()->Completion_queue_memory_base_address);
			}
			break;
		case HostInterface_Types::SATA:
			((SSD_Components::HostInterfaceSATA*)storageSubsystem->GetHostInterface())->SetNcqAddress(
				SATA_hba->GetSataNcqInfo()->Submission_queue_memory_base_address, SATA_hba->GetSataNcqInfo()->Completion_queue_memory_base_address);
		default:
			break;
		}
	}

	if (preconditioning_required) {
		std::vector<Utils::WorkloadStatistics*> workload_stats = getWorkloadsStatistics();
		storageSubsystem->PerformPreconditioning(workload_stats);
		for (auto &stat : workload_stats) {
			delete stat;
		}
	}
}

void HostSystem::ValidateSimulationConfig() 
{
	if (this->IO_flows.size() == 0) {
		PRINT_ERROR("No IO flow is set for host system")
	}
	if (this->PCIe_root_complex == nullptr) {
		PRINT_ERROR("PCIe Root Complex is not set for host system");
	}
	if (this->Link == nullptr) {
		PRINT_ERROR("PCIe Link is not set for host system");
	}
	if (this->PCIe_switch == nullptr) {
		PRINT_ERROR("PCIe Switch is not set for host system")
	}
}

void HostSystem::ExecuteSimulatorEvent(MQSimEngine::SimEvent*)
{
}

void HostSystem::ReportResultsInXML(std::string, Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = ID();
	xmlwriter.WriteOpenTag(tmp);

	for (auto &flow : IO_flows) {
		flow->ReportResultsInXML("Host", xmlwriter);
	}

	xmlwriter.WriteCloseTag();
}

std::vector<Utils::WorkloadStatistics*> HostSystem::getWorkloadsStatistics()
{
	std::vector<Utils::WorkloadStatistics*> stats;

	for (auto &workload : IO_flows) {
		Utils::WorkloadStatistics* s = new Utils::WorkloadStatistics;
		workload->GetStatistics(*s);
		/* Each flow's configured FDP placement intent, gathered centrally so every
		 * flow type carries it without each having to remember to. */
		workload->FillFdpPlacementIdentifier(*s);
		stats.push_back(s);
	}

	return stats;
}

