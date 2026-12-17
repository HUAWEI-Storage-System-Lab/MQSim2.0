#include "StorageSubsystemBuilder.h"
#include "../ssd/TSUOutOfOrder.h"
#include "../ssd/TSUPriorityOutOfOrder.h"
#include "../ssd/AddressMappingUnitBase.h"
#include "../ssd/AddressMappingUnitPageLevel.h"
#include "../ssd/AddressMappingUnitHybrid.h"
#include "../ssd/ONFIChannelBase.h"
#include "../ssd/FlashBlockManagerMultiStream.h"
#include "../ssd/DataCacheManagerFlashAdvanced.h"
#include "../ssd/DataCacheManagerFlashSimple.h"
#include "../ssd/GCAndWLUnitPageLevel.h"
#include "../ssd/ONFIChannelNVDDR2.h"
#include "../ssd/NVMPHYONFINVDDR2.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../communication/RDMANIC.h"
#include "../communication/RDMANetwork.h"
#include "../split_ftl/DPUDevice.h"
#include "../split_ftl/DPUHostInterface.h"
#include "../split_ftl/DataCache.h"
#include "../split_ftl/DpuRequestEngine.h"
#include "../split_ftl/StripePlacementPolicy.h"
#include "../split_ftl/DeviceManager.h"
#include "../communication/CommunicationDefinitions.h"
#include "../ssd/Host_Interface_NVMe_Priorities.h"
#include "../ssd/DeviceParameterSet.h"
#include "../ssd/ZNSConfig.h"
#include "../ssd/ZoneManager.h"
#include "../ssd/AddressMappingUnitZNS.h"
#include "../ssd/FlashBlockManagerZNS.h"
#include "../ssd/GCAndWLUnitZNS.h"

StorageSubsystem* StorageSubsystemBuilder::BuildStorageSubsystem(StorageSubsystemParameterSet* parameters, std::vector<StreamParameterSet> streamConfigs)
{
	/* DeviceParameterSet::Seed is the CONFIGURED
	 * physical seed -- set once by DeserializeFromXml for a real run, or
	 * directly by a test fixture -- and must never be mutated by
	 * construction: a caller who sets a genuinely different seed before a
	 * later call is entitled to see it honoured, and a repeated identical
	 * configuration must always start from the same value.
	 *
	 * `seed_cursor` is the mutable seed-ALLOCATION state this one
	 * construction needs to hand out distinct per-device/per-component
	 * seeds (the pre-existing, intentional "each device differs" behaviour
	 * -- see the N-46/Q-11 comment at the GCAndWLUnitPageLevel construction
	 * site). It is a plain local, read from the configured value exactly
	 * once at the top of this call, threaded by reference through
	 * buildSSDDevice/buildDpuStorageSubsystem, and discarded when this call
	 * returns. DeviceParameterSet::Seed itself is never written here or in
	 * either of those functions any more -- confirmed by this file's own
	 * `grep -n "Seed"`.
	 *
	 * This replaces an earlier process-lifetime capture/restore, which
	 * fixed the repeated-scenario case this exact way
	 * reproduces (ten identical scenarios, one unchanged configuration,
	 * ten different digests) but could not distinguish it from a caller
	 * intentionally reconfiguring the seed between two calls in one
	 * process -- confirmed reachable via the same direct-builder interface
	 * the existing unit tests already use. Construction-local allocation has no such
	 * ambiguity: nothing is ever "restored" from a prior call, because
	 * nothing durable is ever written by any call. */
	int seed_cursor = DeviceParameterSet::Seed;

	switch (parameters->StorageType)
	{
	case StorageSubsystemType::SingleSSD:
		PRINT_MESSAGE("This simulation is based on a single SSD device. Only the Device_Parameter_Set will be taken into account, and all others will be ignored.")
		return buildSSDDevice(parameters->SSD_Device_Configuration, streamConfigs, "SSDDevice", seed_cursor);
	case StorageSubsystemType::JBOF:
		PRINT_MESSAGE("This simulation is based on a SplitFTL architecture with a JBOF logic.")
		return buildDpuStorageSubsystem(*parameters, streamConfigs, DpuPolicyKind::JBOF, seed_cursor);
	case StorageSubsystemType::SimpleSplitFTL:
		PRINT_MESSAGE("This simulation uses the SplitFTL NVMe-oF/RDMA path with a host RNIC, RDMA fabric, OD/DPU target, host FTL, backend PCIe, and SSD.")
		return buildDpuStorageSubsystem(*parameters, streamConfigs, DpuPolicyKind::SPLITFTL_SIMPLE, seed_cursor);
	default:
		throw "The specified Storage Subsystem Type is not supported.\n";
	}
}


SSDDevice* StorageSubsystemBuilder::buildSSDDevice(DeviceParameterSet parameters, std::vector<StreamParameterSet> streamConfigs, sim_object_id_type simulationId, int& seed_cursor, bool single_input_stream)
{
	SSDDevice* device = new SSDDevice(simulationId);
	Simulator->AddObject(device);

	device->Memory_Type = parameters.Memory_Type;

	switch (parameters.Memory_Type)
	{
	case NVM::NVM_Type::FLASH:
	{
		sim_time_type* read_latencies, * write_latencies;
		sim_time_type average_flash_read_latency = 0, average_flash_write_latency = 0; //Required for FTL initialization

		//Step 1: create memory chips (flash chips in our case)
		switch (parameters.Flash_Parameters.Flash_Technology)
		{
		case Flash_Technology_Type::SLC:
			read_latencies = new sim_time_type[1];
			read_latencies[0] = parameters.Flash_Parameters.Page_Read_Latency_LSB;
			write_latencies = new sim_time_type[1];
			write_latencies[0] = parameters.Flash_Parameters.Page_Program_Latency_LSB;
			average_flash_read_latency = read_latencies[0];
			average_flash_write_latency = write_latencies[0];
			break;
		case Flash_Technology_Type::MLC:
			read_latencies = new sim_time_type[2];
			read_latencies[0] = parameters.Flash_Parameters.Page_Read_Latency_LSB;
			read_latencies[1] = parameters.Flash_Parameters.Page_Read_Latency_MSB;
			write_latencies = new sim_time_type[2];
			write_latencies[0] = parameters.Flash_Parameters.Page_Program_Latency_LSB;
			write_latencies[1] = parameters.Flash_Parameters.Page_Program_Latency_MSB;
			average_flash_read_latency = (read_latencies[0] + read_latencies[1]) / 2;
			average_flash_write_latency = (write_latencies[0] + write_latencies[1]) / 2;
			break;
		case Flash_Technology_Type::TLC:
			read_latencies = new sim_time_type[3];
			read_latencies[0] = parameters.Flash_Parameters.Page_Read_Latency_LSB;
			read_latencies[1] = parameters.Flash_Parameters.Page_Read_Latency_CSB1;
			read_latencies[2] = parameters.Flash_Parameters.Page_Read_Latency_MSB;
			write_latencies = new sim_time_type[3];
			write_latencies[0] = parameters.Flash_Parameters.Page_Program_Latency_LSB;
			write_latencies[1] = parameters.Flash_Parameters.Page_Program_Latency_CSB1;
			write_latencies[2] = parameters.Flash_Parameters.Page_Program_Latency_MSB;
			average_flash_read_latency = (read_latencies[0] + read_latencies[1] + read_latencies[2]) / 3;
			average_flash_write_latency = (write_latencies[0] + write_latencies[1] + write_latencies[2]) / 3;
			break;
		case Flash_Technology_Type::QLC:
			read_latencies = new sim_time_type[4];
			read_latencies[0] = parameters.Flash_Parameters.Page_Read_Latency_LSB;
			read_latencies[1] = parameters.Flash_Parameters.Page_Read_Latency_CSB1;
			read_latencies[2] = parameters.Flash_Parameters.Page_Read_Latency_CSB2;
			read_latencies[3] = parameters.Flash_Parameters.Page_Read_Latency_MSB;
			write_latencies = new sim_time_type[4];
			write_latencies[0] = parameters.Flash_Parameters.Page_Program_Latency_LSB;
			write_latencies[1] = parameters.Flash_Parameters.Page_Program_Latency_CSB1;
			write_latencies[2] = parameters.Flash_Parameters.Page_Program_Latency_CSB2;
			write_latencies[3] = parameters.Flash_Parameters.Page_Program_Latency_MSB;
			average_flash_read_latency = (read_latencies[0] + read_latencies[1] + read_latencies[2] + read_latencies[3]) / 4;
			average_flash_write_latency = (write_latencies[0] + write_latencies[1] + write_latencies[2] + write_latencies[3]) / 4;
			break;
		default:
			throw std::invalid_argument("The specified flash technologies is not supported");
		}

		//Step 2: create memory channels to connect chips to the controller
		device->SetChannelConfig(parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel);

		/* M1.2c.  Flash_Comm_Protocol is the public interface-family selector:
		 * NVDDR2 (legacy) and NVLPDDR4 (ONFI 5.0/6.0) are both built through
		 * the SAME shared execution core (NVMPHYONFINVDDR2 over
		 * ONFIChannelBase) -- composition, not a second concrete PHY -- so the
		 * per-channel/chip construction loop below is written once and only
		 * the channel object itself differs per protocol.
		 * DeviceParameterSet::ValidateAndAbortOnError has already rejected
		 * every unsupported combination (contradictory interface/revision,
		 * SCA, an out-of-range timing mode, a conflicting transfer rate), so
		 * this switch only needs to cover the two protocols that validation
		 * allows through; anything else is an internal inconsistency. */
		if (parameters.Flash_Comm_Protocol != SSD_Components::ONFI_Protocol::NVDDR2
			&& parameters.Flash_Comm_Protocol != SSD_Components::ONFI_Protocol::NVLPDDR4)
		{
			throw std::invalid_argument("No implementation is available for the specified flash communication protocol");
		}
		{
			SSD_Components::ONFIChannelBase** channels = new SSD_Components::ONFIChannelBase * [parameters.Flash_Channel_Count];
			for (unsigned int channel_cntr = 0; channel_cntr < parameters.Flash_Channel_Count; channel_cntr++)
			{
				NVM::FlashMemory::FlashChip** chips = new NVM::FlashMemory::FlashChip * [parameters.Chip_No_Per_Channel];
				for (unsigned int chip_cntr = 0; chip_cntr < parameters.Chip_No_Per_Channel; chip_cntr++)
				{
					chips[chip_cntr] = new NVM::FlashMemory::FlashChip(device->ID() + ".Channel." + std::to_string(channel_cntr) + ".Chip." + std::to_string(chip_cntr),
																		channel_cntr,
																		chip_cntr,
																		parameters.Flash_Parameters.Flash_Technology,
																		parameters.Flash_Parameters.Die_No_Per_Chip,
																		parameters.Flash_Parameters.Plane_No_Per_Die,
																		parameters.Flash_Parameters.Block_No_Per_Plane,
																		parameters.Flash_Parameters.Page_No_Per_Block,
																		read_latencies,
																		parameters.Flash_Parameters.One_Shot_Program_Latency,
																		write_latencies,
																		parameters.Flash_Parameters.Block_Erase_Latency,
																		parameters.Flash_Parameters.Suspend_Program_Time, parameters.Flash_Parameters.Suspend_Erase_Time,
																		/*commProtocolDelayRead=*/20, /*commProtocolDelayWrite=*/0, /*commProtocolDelayErase=*/0,
																		/* M2.2 Checkpoint 1.  Real values only when pSLC_Enabled -- otherwise
																		 * the trailing defaults (0) apply and GetCommandExecutionLatencyForMode's
																		 * PSLC branch is simply never reached by any live code path. */
																		DeviceParameterSet::pSLC_Enabled ? DeviceParameterSet::pSLC_Read_Latency_ns : 0,
																		DeviceParameterSet::pSLC_Enabled ? DeviceParameterSet::pSLC_Program_Latency_ns : 0,
																		DeviceParameterSet::pSLC_Enabled ? DeviceParameterSet::pSLC_Erase_Latency_ns : 0);
					Simulator->AddObject(chips[chip_cntr]); //Each simulation object (a child of MQSimEngine::SimObject) should be added to the engine
				}
				if (parameters.Flash_Comm_Protocol == SSD_Components::ONFI_Protocol::NVDDR2) {
					// Legacy: byte-for-byte the construction this has always been.
					channels[channel_cntr] = new SSD_Components::ONFIChannelNVDDR2(channel_cntr, parameters.Chip_No_Per_Channel,
						chips, parameters.Flash_Channel_Width,
						(double)((double)1000 / parameters.Channel_Transfer_Rate) * 2, (double)((double)1000 / parameters.Channel_Transfer_Rate) * 2);
				} else if (parameters.Onfi_Protocol_Mode == SSD_Components::ONFI_Protocol_Mode::SCA) {
					/* M1.3.  SCA: the channel gets a real resource arbiter
					 * (one per channel, since the CA and DQ buses are each a
					 * single shared resource for the whole channel -- see
					 * SCAChannelArbiter.h) and SCA's own timing profile. The
					 * Conventional `timing` profile is still passed (built at
					 * the SAME resolved mode) purely so Timing.TwoUnitData*Time
					 * carries the correct data-burst rate should anything ever
					 * read it on an SCA channel incidentally; the SCA dispatch
					 * path itself reads ScaTiming (and
					 * DataIn/OutTransferTimeSCA), not Timing's command/address
					 * fields. */
					const SSD_Components::ONFIConventionalTimingProfile rate_only = SSD_Components::ONFITiming::BuildConventionalProfile(
						SSD_Components::ONFI_Revision::ONFI_6_0, parameters.Onfi_Timing_Mode, SSD_Components::ONFITimingOverrides(),
						parameters.Onfi_Column_Address_Cycles, parameters.Onfi_Row_Address_Cycles);
					const SSD_Components::SCATimingProfile sca_timing = SSD_Components::ONFITiming::BuildSCAProfile(parameters.Onfi_Timing_Mode,
						parameters.Onfi_Column_Address_Cycles, parameters.Onfi_Row_Address_Cycles);
					channels[channel_cntr] = new SSD_Components::ONFIChannelBase(channel_cntr, parameters.Chip_No_Per_Channel,
						chips, SSD_Components::ONFI_Protocol::NVLPDDR4, parameters.Flash_Channel_Width,
						rate_only, parameters.Flash_Parameters.Die_No_Per_Chip, /*enableSCA=*/true, &sca_timing);
				} else {
					channels[channel_cntr] = new SSD_Components::ONFIChannelBase(channel_cntr, parameters.Chip_No_Per_Channel,
						chips, SSD_Components::ONFI_Protocol::NVLPDDR4, parameters.Flash_Channel_Width,
						SSD_Components::ONFITiming::BuildConventionalProfile(
							parameters.Onfi_Revision, parameters.Onfi_Timing_Mode, parameters.Onfi_Overrides,
							parameters.Onfi_Column_Address_Cycles, parameters.Onfi_Row_Address_Cycles));
				}
				device->Channels.push_back(std::unique_ptr<SSD_Components::NVMChannelBase>(channels[channel_cntr])); //Channels should not be added to the simulator core, they are passive object that do not handle any simulation event
			}

			//Step 3: create channel controller and connect channels to it
			SSD_Components::NVMPHYONFINVDDR2* phy = new SSD_Components::NVMPHYONFINVDDR2(device->ID() + ".PHY", channels, parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
				device->Statistics);
			device->SetPHY(phy);
			Simulator->AddObject(phy);
		}
		delete[] read_latencies;
		delete[] write_latencies;

		//Steps 4 - 8: create FTL components and connect them together
		SSD_Components::FTL* ftl = new SSD_Components::FTL(device->ID() + ".FTL", nullptr, parameters.Flash_Channel_Count,
			parameters.Chip_No_Per_Channel, parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
			parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
			parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, average_flash_read_latency, average_flash_write_latency, parameters.Overprovisioning_Ratio,
			parameters.Flash_Parameters.Block_PE_Cycles_Limit, seed_cursor++,
			device->Statistics);
		ftl->PHY = (SSD_Components::NVMPHYONFI*)device->GetPHY();
		Simulator->AddObject(ftl);
		device->SetFirmware(ftl);

		//Step 5: create TSU
		SSD_Components::TSUBase* tsu;
		bool erase_suspension = false, program_suspension = false;
		if (parameters.Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::PROGRAM)
		{
			program_suspension = true;
		}
		if (parameters.Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::ERASE)
		{
			erase_suspension = true;
		}
		if (parameters.Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::PROGRAM_ERASE)
		{
			program_suspension = true;
			erase_suspension = true;
		}
		switch (parameters.Transaction_Scheduling_Policy)
		{
		case SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER:
			tsu = new SSD_Components::TSUOutOfOrder(ftl->ID() + ".TSU",
													ftl,
													static_cast<SSD_Components::NVMPHYONFINVDDR2*>(device->GetPHY()),
													parameters.Flash_Parameters.Flash_Technology,
													parameters.Flash_Channel_Count,
													parameters.Chip_No_Per_Channel,
													parameters.Flash_Parameters.Die_No_Per_Chip,
													parameters.Flash_Parameters.Plane_No_Per_Die,
													parameters.Preferred_suspend_write_time_for_read,
													parameters.Preferred_suspend_erase_time_for_read,
													parameters.Preferred_suspend_erase_time_for_write,
													erase_suspension,
													program_suspension,
													parameters.Flash_Parameters.One_Shot_Programming_Enabled);
			break;
		case SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER:
			tsu = new SSD_Components::TSUPriorityOutOfOrder(ftl->ID() + ".TSU",
															ftl, 
															static_cast<SSD_Components::NVMPHYONFINVDDR2*>(device->GetPHY()),
															parameters.Flash_Parameters.Flash_Technology,
															parameters.Flash_Channel_Count,
															parameters.Chip_No_Per_Channel,
															parameters.Flash_Parameters.Die_No_Per_Chip,
															parameters.Flash_Parameters.Plane_No_Per_Die,
															parameters.Preferred_suspend_write_time_for_read,
															parameters.Preferred_suspend_erase_time_for_read,
															parameters.Preferred_suspend_erase_time_for_write,
															erase_suspension,
															program_suspension,
															parameters.Flash_Parameters.One_Shot_Programming_Enabled);
			break;
		default:
			throw std::invalid_argument("No implementation is available for the specified transaction scheduling algorithm");
		}
		Simulator->AddObject(tsu);
		ftl->TSU = tsu;

		//Step 6: create Flash_Block_Manager
		SSD_Components::FlashBlockManagerBase* fbm = nullptr;
		if (parameters.Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::ZNS)
		{
			device->ZNS_Config.reset(new SSD_Components::ZNSConfig(
				parameters.Flash_Channel_Count,
				parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip,
				parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane,
				parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				parameters.ZNS_Stripe_Channels,
				parameters.ZNS_Stripe_Chips,
				parameters.ZNS_Stripe_Dies,
				parameters.ZNS_Stripe_Planes,
				parameters.ZNS_Blocks_Per_Zone,
				parameters.ZNS_Max_Open_Resources,
				parameters.ZNS_Max_Active_Resources,
				parameters.ZNS_Zone_Append_Size_Limit_KB,
				parameters.Flash_Parameters.Page_Capacity));

			PRINT_MESSAGE("ZNS subsystem initialised: "
				<< device->ZNS_Config->TotalZones() << " zones, "
				<< device->ZNS_Config->ZoneCapacitySectors() << " sectors capacity, "
				<< device->ZNS_Config->ZoneSizeSectors() << " sectors size, "
				<< "MOR=" << device->ZNS_Config->MaxOpenResources() << ", "
				<< "MAR=" << device->ZNS_Config->MaxActiveResources());

			device->Zone_Manager.reset(new SSD_Components::ZoneManager(device->ZNS_Config.get()));

			fbm = new SSD_Components::FlashBlockManagerZNS(nullptr,
				parameters.Flash_Parameters.Block_PE_Cycles_Limit,
				parameters.Flash_Channel_Count,
				parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip,
				parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane,
				parameters.Flash_Parameters.Page_No_Per_Block,
				device->ZNS_Config.get(),
				parameters.Flash_Parameters.Flash_Technology);

			device->Zone_Manager->SetFlashBlockManagerZNS(static_cast<SSD_Components::FlashBlockManagerZNS*>(fbm));
		}
		else if (parameters.NVMeFDPEnabled)
		{
			/* M2.7 Checkpoints A-D.  DeviceParameterSet accepts pSLC_Enabled=true
			 * with FDP under NVMeFDPMode=PERSISTENTLY_ISOLATED (D3). Checkpoint
			 * B gave FlashBlockManagerFDP's constructor real
			 * pslc_enabled/pslc_reservation_percent/... parameters and an inert
			 * PSLC_Data_wf shell; Checkpoint C gave it the real physical
			 * carve-out, AllocateBlockPagePslcUserWrite (lazy, per-RUH
			 * acquisition and foreground pSLC write routing), and the
			 * ResolvePslcFrontierIndex/PslcAllowsLazyFrontierAcquisition
			 * overrides AddressMappingUnitPageLevel's single, shared routing
			 * call site uses polymorphically.
			 *
			 * Checkpoint D's own guard -- which refused a full workload here
			 * until fold-back was proven safe for FDP end-to-end -- is REMOVED
			 * here, not merely narrowed, having found and closed a genuine
			 * contradiction between the architecture document's own prediction
			 * ("expected to require no fold-back code changes") and the actual
			 * implementation: FlashBlockManagerFDP::AllocateBlockPageUserWrite
			 * never called CheckFoldbackRequired, unlike
			 * FlashBlockManagerMultiStream's own, identical call there (M2.5
			 * Checkpoint 4, Stage 7/8) -- meaning fold-back could never run
			 * again for FDP once admission closed via a native-bypass write,
			 * exactly the gap that fix was written to prevent for MultiStream.
			 * One line, mirrored from that existing, already-qualified call
			 * site, closes it (see AllocateBlockPageUserWrite's own comment).
			 * With that fix in place, tests/unit/test_fdp_pslc_foldback_migration.cpp
			 * drives real fold-back for FDP through the complete, unstubbed
			 * production stack (real FlashChip/PHY/TSU/AMU/GC-WL-unit, not
			 * mocks) and confirms, by direct observation: the full
			 * admission-close/victim-select/reserve/migrate/reclaim/reopen/reuse
			 * lifecycle; the central placement invariant (Source.RGI==
			 * Destination.RGI, Source.RUH==Destination.RUH, unchanged through
			 * migration); no cross-RUH mixing even when two RUHs' blocks become
			 * simultaneously eligible; repeated refill/reclaim cycles on the
			 * same physical block; and safe, non-fabricating native bypass
			 * under pool exhaustion from many small, never-filled frontiers.
			 * A real CLI run of this exact code path (the committed gc_pressure
			 * fixture, FDP+pSLC+PERSISTENTLY_ISOLATED, both QLC and TLC)
			 * independently confirms this: 30000/30000 requests serviced,
			 * byte-identical across repeated runs, and fold-back/native-GC
			 * statistics that are internally self-consistent (Foldback_Victims
			 * == PSLC_Blocks_Reclaimed == PSLC_Erase_Count;
			 * Foldback_Pages_Read == Foldback_Pages_Written) and numerically
			 * match FlashBlockManagerMultiStream's own, already-qualified
			 * worked example on the identical fixture/geometry
			 * (docs/pslc/PSLC_FEATURE_GUIDE.md). This guard's removal does
			 * not, and did not, affect FlashBlockManagerMultiStream's own
			 * branch below -- pSLC without FDP stays fully qualified and
			 * unaffected. */
			fbm = new SSD_Components::FlashBlockManagerFDP(nullptr,
				parameters.Flash_Parameters.Block_PE_Cycles_Limit,
				(unsigned int)streamConfigs.size(),
				parameters.Flash_Channel_Count,
				parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip,
				parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane,
				parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.NVMeFDPMode,
				parameters.Flash_Parameters.Flash_Technology,
				parameters.pSLC_Enabled,
				parameters.pSLC_Reservation_Percent,
				parameters.pSLC_Fold_High_Watermark_Percent,
				parameters.pSLC_Fold_Low_Watermark_Percent,
				parameters.pSLC_Foldback_Reserve_Blocks_Per_Plane,
				parameters.pSLC_Max_Erase_Count);
		}
		else
		{
			fbm = new SSD_Components::FlashBlockManagerMultiStream(nullptr,
				parameters.Flash_Parameters.Block_PE_Cycles_Limit,
				(unsigned int)streamConfigs.size(),
				parameters.Flash_Channel_Count,
				parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip,
				parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane,
				parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.Flash_Parameters.Flash_Technology,
				// M2.4 Checkpoint 3 (Stage A).  DeviceParameterSet rejects
				// pSLC_Enabled=true for the ZNS/FDP branches above, so this is
				// the only branch that ever constructs with pslc_enabled=true.
				parameters.pSLC_Enabled,
				parameters.pSLC_Reservation_Percent,
				// M2.5 Checkpoint 4 (Stage 7).
				parameters.pSLC_Fold_High_Watermark_Percent,
				parameters.pSLC_Fold_Low_Watermark_Percent,
				parameters.pSLC_Foldback_Reserve_Blocks_Per_Plane,
				parameters.pSLC_Max_Erase_Count);
		}
		ftl->BlockManager = fbm;

		//Step 7: create Address_Mapping_Unit
		SSD_Components::AddressMappingUnitBase* amu;
		std::vector<std::vector<flash_channel_ID_type>> flow_channel_id_assignments;
		std::vector<std::vector<flash_chip_ID_type>> flow_chip_id_assignments;
		std::vector<std::vector<flash_die_ID_type>> flow_die_id_assignments;
		std::vector<std::vector<flash_plane_ID_type>> flow_plane_id_assignments;
		unsigned int stream_count = 0;
		for (unsigned int i = 0; i < streamConfigs.size(); i++)
		{
			switch (parameters.HostInterface_Type)
			{
			case HostInterface_Types::SATA:
			{
				stream_count = 1;
				std::vector<flash_channel_ID_type> channel_ids;
				flow_channel_id_assignments.push_back(channel_ids);
				for (unsigned int j = 0; j < parameters.Flash_Channel_Count; j++)
				{
					flow_channel_id_assignments[i].push_back(j);
				}
				std::vector<flash_chip_ID_type> chip_ids;
				flow_chip_id_assignments.push_back(chip_ids);
				for (unsigned int j = 0; j < parameters.Chip_No_Per_Channel; j++)
				{
					flow_chip_id_assignments[i].push_back(j);
				}
				std::vector<flash_die_ID_type> die_ids;
				flow_die_id_assignments.push_back(die_ids);
				for (unsigned int j = 0; j < parameters.Flash_Parameters.Die_No_Per_Chip; j++)
				{
					flow_die_id_assignments[i].push_back(j);
				}
				std::vector<flash_plane_ID_type> plane_ids;
				flow_plane_id_assignments.push_back(plane_ids);
				for (unsigned int j = 0; j < parameters.Flash_Parameters.Plane_No_Per_Die; j++)
				{
					flow_plane_id_assignments[i].push_back(j);
				}
				break;
			}
			case HostInterface_Types::NVME:
			{
				stream_count = (unsigned int)streamConfigs.size();
				std::vector<flash_channel_ID_type> channel_ids;
				flow_channel_id_assignments.push_back(channel_ids);
				if ((streamConfigs.at(i)).Channel_No > 0 && (streamConfigs.at(i)).Channel_IDs != nullptr) {
					for (int j = 0; j < (streamConfigs.at(i)).Channel_No; j++) {
						flow_channel_id_assignments[i].push_back((streamConfigs.at(i)).Channel_IDs[j]);
					}
				} else {
					for (unsigned int j = 0; j < parameters.Flash_Channel_Count; j++) {
						flow_channel_id_assignments[i].push_back(j);
					}
				}
				std::vector<flash_chip_ID_type> chip_ids;
				flow_chip_id_assignments.push_back(chip_ids);
				if ((streamConfigs.at(i)).Chip_No > 0 && (streamConfigs.at(i)).Chip_IDs != nullptr) {
					for (int j = 0; j < (streamConfigs.at(i)).Chip_No; j++) {
						flow_chip_id_assignments[i].push_back((streamConfigs.at(i)).Chip_IDs[j]);
					}
				} else {
					for (unsigned int j = 0; j < parameters.Chip_No_Per_Channel; j++) {
						flow_chip_id_assignments[i].push_back(j);
					}
				}
				std::vector<flash_die_ID_type> die_ids;
				flow_die_id_assignments.push_back(die_ids);
				if ((streamConfigs.at(i)).Die_No > 0 && (streamConfigs.at(i)).Die_IDs != nullptr) {
					for (int j = 0; j < (streamConfigs.at(i)).Die_No; j++) {
						flow_die_id_assignments[i].push_back((streamConfigs.at(i)).Die_IDs[j]);
					}
				} else {
					for (unsigned int j = 0; j < parameters.Flash_Parameters.Die_No_Per_Chip; j++) {
						flow_die_id_assignments[i].push_back(j);
					}
				}
				std::vector<flash_plane_ID_type> plane_ids;
				flow_plane_id_assignments.push_back(plane_ids);
				if ((streamConfigs.at(i)).Plane_No > 0 && (streamConfigs.at(i)).Plane_IDs != nullptr) {
					for (int j = 0; j < (streamConfigs.at(i)).Plane_No; j++) {
						flow_plane_id_assignments[i].push_back((streamConfigs.at(i)).Plane_IDs[j]);
					}
				} else {
					for (unsigned int j = 0; j < parameters.Flash_Parameters.Plane_No_Per_Die; j++) {
						flow_plane_id_assignments[i].push_back(j);
					}
				}
				break;
			}
			default:
				break;
			}
		}

		/* THE DEVICE'S OWN STREAM TOPOLOGY, which is not always the host's.
		 *
		 * `stream_count` and the four `flow_*_id_assignments` above describe the
		 * HOST's flows, and they still do: the process-wide host view below is
		 * built from them unchanged.  But a backend SSD behind a DPU registers
		 * exactly ONE input stream -- buildJbofOrSplitFtl calls CreateNewStream
		 * once per backend -- and every request that reaches it is stamped with
		 * local stream id 0, because the backend fetches through a single queue
		 * pair.  Dimensioning that device for the host's flow count sized its
		 * mapping domains, its write-coalescing vectors and its reported stream
		 * list for streams that are never registered, and divided its logical
		 * address space among flows that never address it: with two host flows
		 * each backend domain mapped half the device while its one stream was
		 * handed the whole namespace, which is an LPA the mapping unit cannot
		 * resolve.
		 *
		 * So the device's own resources are dimensioned for the streams the
		 * device actually has, and that one stream owns the whole device.  The
		 * host's flows keep their identity upstream, in the DPU's own interface
		 * and in the placement metadata and parent correlation the DPU carries;
		 * nothing here collapses them. */
		unsigned int device_stream_count = stream_count;
		std::vector<std::vector<flash_channel_ID_type>> device_channel_id_assignments = flow_channel_id_assignments;
		std::vector<std::vector<flash_chip_ID_type>> device_chip_id_assignments = flow_chip_id_assignments;
		std::vector<std::vector<flash_die_ID_type>> device_die_id_assignments = flow_die_id_assignments;
		std::vector<std::vector<flash_plane_ID_type>> device_plane_id_assignments = flow_plane_id_assignments;
		if (single_input_stream) {
			device_stream_count = 1;
			std::vector<flash_channel_ID_type> all_channels;
			for (unsigned int j = 0; j < parameters.Flash_Channel_Count; j++) all_channels.push_back((flash_channel_ID_type)j);
			std::vector<flash_chip_ID_type> all_chips;
			for (unsigned int j = 0; j < parameters.Chip_No_Per_Channel; j++) all_chips.push_back((flash_chip_ID_type)j);
			std::vector<flash_die_ID_type> all_dies;
			for (unsigned int j = 0; j < parameters.Flash_Parameters.Die_No_Per_Chip; j++) all_dies.push_back((flash_die_ID_type)j);
			std::vector<flash_plane_ID_type> all_planes;
			for (unsigned int j = 0; j < parameters.Flash_Parameters.Plane_No_Per_Die; j++) all_planes.push_back((flash_plane_ID_type)j);
			device_channel_id_assignments.assign(1, all_channels);
			device_chip_id_assignments.assign(1, all_chips);
			device_die_id_assignments.assign(1, all_dies);
			device_plane_id_assignments.assign(1, all_planes);
		}

		// How this device's flash is divided among the streams IT has, from this
		// device's own geometry and its own stream-to-plane assignment.  Its
		// address mapping unit gets this one; a device built later has its own.
		const Utils::LogicalAddressPartition device_address_partition(parameters.HostInterface_Type, device_stream_count,
			parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel, parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
			device_channel_id_assignments, device_chip_id_assignments, device_die_id_assignments, device_plane_id_assignments,
			parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
			parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters.Overprovisioning_Ratio);

		// The host's view of the address space, which the first device built
		// defines for the whole simulation; later calls are ignored, as before.
		Utils::LogicalAddressPartitioningUnit::AllocateLogicalAddressForFlows(parameters.HostInterface_Type, (unsigned int)streamConfigs.size(),
			parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel, parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
			flow_channel_id_assignments, flow_chip_id_assignments, flow_die_id_assignments, flow_plane_id_assignments,
			parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
			parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters.Overprovisioning_Ratio);
		switch (parameters.Address_Mapping)
		{
		case SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL:
			if (parameters.Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::ZNS) {
				amu = new SSD_Components::AddressMappingUnitZNS(
					ftl->ID() + ".AddressMappingUnit",
					ftl,
					(SSD_Components::NVMPHYONFI*)device->GetPHY(),
					fbm,
					parameters.Ideal_Mapping_Table,
					device_stream_count,
					parameters.Flash_Channel_Count,
					parameters.Chip_No_Per_Channel,
					parameters.Flash_Parameters.Die_No_Per_Chip,
					parameters.Flash_Parameters.Plane_No_Per_Die,
					parameters.Flash_Parameters.Block_No_Per_Plane,
					parameters.Flash_Parameters.Page_No_Per_Block,
					parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
					parameters.Flash_Parameters.Page_Capacity,
					parameters.Overprovisioning_Ratio,
					device->ZNS_Config.get(),
					device->Statistics,
					parameters.CMT_Sharing_Mode);
				static_cast<SSD_Components::AddressMappingUnitZNS*>(amu)->SetZoneManager(device->Zone_Manager.get());
			} else {
				amu = new SSD_Components::AddressMappingUnitPageLevel(
					ftl->ID() + ".AddressMappingUnit",
					ftl,
					(SSD_Components::NVMPHYONFI*)device->GetPHY(),
					fbm,
					parameters.Ideal_Mapping_Table,
					parameters.CMT_Capacity,
					parameters.Plane_Allocation_Scheme,
					device_stream_count,
					parameters.Flash_Channel_Count,
					parameters.Chip_No_Per_Channel,
					parameters.Flash_Parameters.Die_No_Per_Chip,
					parameters.Flash_Parameters.Plane_No_Per_Die,
					device_channel_id_assignments,
					device_chip_id_assignments,
					device_die_id_assignments,
					device_plane_id_assignments,
					parameters.Flash_Parameters.Block_No_Per_Plane,
					parameters.Flash_Parameters.Page_No_Per_Block,
					parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
					parameters.Flash_Parameters.Page_Capacity,
					parameters.Overprovisioning_Ratio,
					parameters.NVMeFDPEnabled,
					device->Statistics,
					device_address_partition,
					parameters.CMT_Sharing_Mode,
					/*fold_large_addresses=*/true,
					parameters.pSLC_Enabled,
					parameters.pSLC_Reservation_Percent,
					parameters.Flash_Parameters.Flash_Technology);
			}
			break;
		case SSD_Components::Flash_Address_Mapping_Type::HYBRID:
			amu = new SSD_Components::AddressMappingUnitHybrid(ftl->ID() + ".AddressMappingUnit", ftl, (SSD_Components::NVMPHYONFI*)device->GetPHY(),
				fbm, parameters.Ideal_Mapping_Table, device_stream_count,
				parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel, parameters.Flash_Parameters.Die_No_Per_Chip,
				parameters.Flash_Parameters.Plane_No_Per_Die, parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters.Flash_Parameters.Page_Capacity, parameters.Overprovisioning_Ratio,
				device->Statistics);
			break;
		default:
			throw std::invalid_argument("No implementation is available fo the secified address mapping strategy");
		}
		Simulator->AddObject(amu);
		ftl->Address_Mapping_Unit = amu;

		//Step 8: create GC_and_WL_unit
		double max_rho = 0;
		for (unsigned int i = 0; i < streamConfigs.size(); i++)
		{
			if ((streamConfigs.at(i)).Initial_Occupancy_Percentage > max_rho)
			{
				max_rho = (streamConfigs.at(i)).Initial_Occupancy_Percentage;
			}
		}
		max_rho /= 100; //Convert from percentage to a value between zero and 1
		SSD_Components::GCAndWLUnitBase* gcwl;
		if (parameters.Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::ZNS) {
			gcwl = new SSD_Components::GCAndWLUnitZNS(ftl->ID() + ".GCandWLUnit", amu, fbm, tsu, (SSD_Components::NVMPHYONFI*)device->GetPHY(),
				parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				device->Statistics);
		} else {
			gcwl = new SSD_Components::GCAndWLUnitPageLevel(ftl->ID() + ".GCandWLUnit", amu, fbm, tsu, (SSD_Components::NVMPHYONFI*)device->GetPHY(),
				parameters.GC_Block_Selection_Policy, parameters.GC_Exec_Threshold, parameters.Preemptible_GC_Enabled, parameters.GC_Hard_Threshold,
				parameters.Flash_Channel_Count, parameters.Chip_No_Per_Channel,
				parameters.Flash_Parameters.Die_No_Per_Chip, parameters.Flash_Parameters.Plane_No_Per_Die,
				parameters.Flash_Parameters.Block_No_Per_Plane, parameters.Flash_Parameters.Page_No_Per_Block,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters.Use_Copyback_for_GC, max_rho,
				device->Statistics, 10,
				/* N-46/Q-11.  This call used to stop here, so the seed argument
				 * landed on the NEXT parameter -- `bool dynamic_wearleveling_enabled`
				 * -- and the three after it fell through to the constructor's
				 * defaults.  The configured wear-levelling controls never reached
				 * the unit, and its random generator was seeded 432 on every
				 * device, so in a multi-device configuration every backend shared
				 * one garbage-collection stream.  The seed was not merely dropped
				 * either: converted to bool it DECIDED dynamic wear levelling, so a
				 * consumed value of 0 disabled it whatever the configuration said.
				 * The seed-consuming argument stays exactly once and in the same
				 * place in the file's consumption order -- only its destination,
				 * and the variable it consumes from, has
				 * changed: `seed_cursor`, this construction's own local
				 * allocation state, not DeviceParameterSet::Seed itself. */
				parameters.Dynamic_Wearleveling_Enabled,
				parameters.Static_Wearleveling_Enabled,
				parameters.Static_Wearleveling_Threshold,
				seed_cursor++);
		}
		Simulator->AddObject(gcwl);
		fbm->SetGCAndWLUnit(gcwl);
		// Attach this device's own erase histogram, which its FTL owns.  Every
		// backend SSD built in a loop above gets its own; before this, all of them
		// wrote one class-static array.
		fbm->SetEraseHistogram(&ftl->EraseHistogram());
		ftl->GC_and_WL_Unit = gcwl;

		//Step 9: create Data_Cache_Manager
		SSD_Components::DataCacheManagerBase* dcm;
		// One mode per declared flow, for the cache manager of this device.  A
		// vector rather than `new Caching_Mode[]`: the manager copies what it
		// needs, and the array this used to allocate was never freed.
		/* One entry per stream THIS DEVICE has.  A single-stream backend carries
		 * every host flow's traffic on its one stream, so it takes the first
		 * flow's mode; that is also the only entry the cache manager could ever
		 * have read on such a device, because its requests are stamped stream 0. */
		std::vector<SSD_Components::Caching_Mode> caching_modes(device_stream_count);
		for (unsigned int i = 0; i < device_stream_count && i < streamConfigs.size(); i++)
		{
			caching_modes[i] = (streamConfigs.at(i)).Device_Level_Data_Caching_Mode;
		}


		unsigned int backPressureBufferMaxDepth = parameters.Flash_Channel_Count * parameters.Chip_No_Per_Channel * parameters.Flash_Parameters.Die_No_Per_Chip * parameters.Flash_Parameters.Plane_No_Per_Die * 10;
		if (parameters.Flash_Parameters.One_Shot_Programming_Enabled)
		{
			switch (parameters.Flash_Parameters.Flash_Technology) {
			case Flash_Technology_Type::TLC:
				backPressureBufferMaxDepth *= 3;
				break;
			case Flash_Technology_Type::QLC:
				backPressureBufferMaxDepth *= 4;
				break;
			default:
				break;
			}
		}
		switch (parameters.Caching_Mechanism)
		{
		case SSD_Components::Caching_Mechanism::SIMPLE:
			dcm = new SSD_Components::DataCacheManagerFlashSimple(device->ID() + ".DataCache",
				nullptr, 
				ftl,
				(SSD_Components::NVMPHYONFI*)device->GetPHY(),
				parameters.Data_Cache_Capacity,
				parameters.Data_Cache_DRAM_Row_Size,
				parameters.Data_Cache_DRAM_Data_Rate,
				parameters.Data_Cache_DRAM_Data_Busrt_Size,
				parameters.Data_Cache_DRAM_tRCD,
				parameters.Data_Cache_DRAM_tCL,
				parameters.Data_Cache_DRAM_tRP,
				caching_modes,
				parameters.Data_Cache_Sharing_Mode,
				device_stream_count,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				backPressureBufferMaxDepth,
				parameters.Data_Cache_Dirty_Writeback_High_Watermark,
				parameters.Data_Cache_Dirty_Writeback_Low_Watermark,
				parameters.Write_Staging_SRAM_Capacity,
				parameters.Write_Staging_SRAM_Bandwidth_MBps,
				parameters.Write_Staging_DRAM_Capacity);

			break;
		case SSD_Components::Caching_Mechanism::ADVANCED:
			dcm = new SSD_Components::DataCacheManagerFlashAdvanced(device->ID() + ".DataCache",
				nullptr,
				ftl,
				(SSD_Components::NVMPHYONFI*)device->GetPHY(),
				parameters.Data_Cache_Capacity,
				parameters.Data_Cache_DRAM_Row_Size,
				parameters.Data_Cache_DRAM_Data_Rate,
				parameters.Data_Cache_DRAM_Data_Busrt_Size,
				parameters.Data_Cache_DRAM_tRCD,
				parameters.Data_Cache_DRAM_tCL,
				parameters.Data_Cache_DRAM_tRP,
				caching_modes,
				parameters.Data_Cache_Sharing_Mode,
				device_stream_count,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				backPressureBufferMaxDepth,
				parameters.Data_Cache_Dirty_Writeback_High_Watermark,
				parameters.Data_Cache_Dirty_Writeback_Low_Watermark);

			break;
		default:
			PRINT_ERROR("Unknown data caching mechanism!")
		}

		Simulator->AddObject(dcm);
		ftl->Data_cache_manager = dcm;
		device->Cache_manager.reset(dcm);

		//Step 10: create Host_Interface
		SSD_Components::HostInterfaceBase* hostInterface = nullptr;
		switch (parameters.HostInterface_Type)
		{
		case HostInterface_Types::NVME:
			/* This SSD's own consumer window, whether it is a standalone device or a
			 * backend behind a DPU.  Zero would be a device that may never have a
			 * command in progress; 1 is legal and stays legal. */
			if (parameters.Queue_Fetch_Size == 0) {
				PRINT_ERROR("Queue_Fetch_Size is 0 for " << device->ID() << ", so this SSD could never "
					<< "have a command in progress. It must be at least 1.")
			}
			hostInterface = new SSD_Components::HostInterfaceNVMe(
				device->ID() + ".HostInterface",
				Utils::LogicalAddressPartitioningUnit::GetTotalDeviceLhaCount(),
				parameters.IO_Queue_Depth,
				parameters.IO_Queue_Depth,
				device_stream_count,
				parameters.Queue_Fetch_Size,
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				dcm,
				parameters.NVMeFDPEnabled,
				parameters.Host_Interface_Request_Processing_Delay,
				parameters.Write_Completion_Coalescing_Delay,
				parameters.Write_Completion_Coalescing_Threshold,
				parameters.Write_Completion_Coalescing_Min_InFlight);
			break;
		case HostInterface_Types::SATA:
			/* A5.4 P4 NCQ-capacity fix: the same requirement NVMe's own branch
			 * enforces above, for the same reason -- see
			 * InputStreamManagerSATA::queue_fetch_size_'s comment for what this
			 * parameter now governs on the SATA side, which it never did before. */
			if (parameters.Queue_Fetch_Size == 0) {
				PRINT_ERROR("Queue_Fetch_Size is 0 for " << device->ID() << ", so this SSD could never "
					<< "have a command in progress. It must be at least 1.")
			}
			hostInterface = new SSD_Components::HostInterfaceSATA(
				device->ID() + ".HostInterface",
				parameters.IO_Queue_Depth,
				Utils::LogicalAddressPartitioningUnit::GetTotalDeviceLhaCount(),
				parameters.Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
				dcm,
				parameters.Host_Interface_Request_Processing_Delay,
				parameters.NVMeFDPEnabled,
				parameters.Queue_Fetch_Size);

			break;
		default:
			break;
		}
		device->SetHostInterface(hostInterface);
		Simulator->AddObject(hostInterface);
		dcm->SetHostInterface(hostInterface);
		break;
	}
	default:
		throw std::invalid_argument("Undefined NVM type specified ");
	} // switch (Memory_Type)

	if (parameters.Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::ZNS)
	{
		if (auto* nvme_hi = dynamic_cast<SSD_Components::HostInterfaceNVMe*>(device->GetHostInterface()))
		{
			nvme_hi->SetZoneManager(device->Zone_Manager.get());
		}
	}

	return device;
}

/* ONE physical construction path for every DPU-hosted topology.
 *
 * Stage 6B.7 converged what used to be two copied builders.  External `JBOF` and
 * external `SplitFTLSimple` now differ by exactly one argument -- which placement
 * policy the shared request engine is given -- and by whether a DPU data cache is
 * attached, which is a physical difference recorded in jbof_splitftl_parity.md
 * rather than a policy one.
 *
 * Everything else is identical by construction, not by convention: the RDMA
 * fabric, both RNICs, the NVMe-oF target timing, the DPU, the DeviceManager, the
 * backend PCIe topology and the backend SSDs all come from the same statements
 * and the same parameters. */
SplitFTLComponents::DPUDevice* StorageSubsystemBuilder::buildDpuStorageSubsystem(
	StorageSubsystemParameterSet parameters,
	std::vector<StreamParameterSet> streamConfigs,
	DpuPolicyKind policy_kind,
	int& seed_cursor)
{
	/* The external mode name selects a placement POLICY and nothing else.  It does
	 * not decide what hardware the DPU has -- see the note on DRAM staging below. */
	const char* const mode_name = policy_kind == DpuPolicyKind::SPLITFTL_SIMPLE
		? "SplitFTLSimple" : "JBOF";

	// ---- validation that needs no constructed state ------------------------
	if (parameters.SSD_Device_Count == 0) {
		PRINT_ERROR(mode_name << " requires at least one backend SSD, but SSD_Device_Count is 0.")
	}
	if (parameters.SSD_Device_Configuration.HostInterface_Type != HostInterface_Types::NVME) {
		PRINT_ERROR(mode_name << " backends must use the NVMe host interface; the configured backend "
			<< "interface is not NVMe. A non-NVMe backend cannot be attached to the DPU's backend "
			<< "queues, and skipping it silently would build a subsystem with fewer backends than "
			<< "were asked for.")
	}

	const unsigned int backend_page_size_in_byte = parameters.SSD_Device_Configuration.Flash_Parameters.Page_Capacity;
	unsigned int dpu_page_size_in_byte = parameters.DPU_Configuration.JBOF_Logical_Page_Size;
	if (dpu_page_size_in_byte == 0) {
		/* Unset means "the backend's page", which is the only value the checks
		 * below accept anyway.  A default, not a silent fallback from an invalid
		 * value: a configured mismatch still fails. */
		dpu_page_size_in_byte = backend_page_size_in_byte;
	}
	if (dpu_page_size_in_byte == 0) {
		PRINT_ERROR(mode_name << ": the DPU logical page size is 0 and the backend flash page size is "
			<< "also 0, so the page granularity is undefined.")
	}
	if (dpu_page_size_in_byte % SECTOR_SIZE_IN_BYTE != 0) {
		PRINT_ERROR(mode_name << ": the DPU logical page size is " << dpu_page_size_in_byte
			<< " bytes, which is not a multiple of the " << SECTOR_SIZE_IN_BYTE
			<< "-byte host logical block. A logical page must be a whole number of host blocks.")
	}
	if (dpu_page_size_in_byte != backend_page_size_in_byte) {
		PRINT_ERROR(mode_name << ": the DPU logical page size is " << dpu_page_size_in_byte
			<< " bytes but every backend SSD has a " << backend_page_size_in_byte << "-byte page. "
			<< "The DPU logical page size must equal the backend page size, or a page-sized write "
			<< "would straddle two flash pages on the device it lands on.")
	}
	const unsigned int blocks_per_page = dpu_page_size_in_byte / SECTOR_SIZE_IN_BYTE;

	/* The stripe unit in whole pages; 0 is the default one-page stripe.  A unit
	 * that is not whole pages would split a page across two SSDs, so it is refused. */
	const unsigned int stripe_unit_sectors = parameters.DPU_Configuration.Stripe_Unit_Sectors;
	if (stripe_unit_sectors != 0 && stripe_unit_sectors % blocks_per_page != 0) {
		PRINT_ERROR(mode_name << ": Stripe_Unit_Sectors is " << stripe_unit_sectors << " sectors, "
			<< "which is not a whole number of " << blocks_per_page << "-sector ("
			<< dpu_page_size_in_byte << "-byte) logical pages. The stripe unit must be 0 (one page) "
			<< "or a positive multiple of " << blocks_per_page << ", or one page would be split "
			<< "across two backend SSDs.")
	}
	const unsigned int pages_per_stripe_unit =
		stripe_unit_sectors == 0 ? 1 : stripe_unit_sectors / blocks_per_page;

	// ---- 1. host and DPU RDMA NICs, and the fabric between them -------------
	auto* rdma_network = new Communication_Components::RDMANetwork("RDMANetwork",
		parameters.DPU_Configuration.RDMA_Bandwidth,
		parameters.DPU_Configuration.RDMA_Latency,
		parameters.DPU_Configuration.RDMA_MTU,
		parameters.DPU_Configuration.RDMA_Packet_Overhead,
		parameters.DPU_Configuration.RDMA_NIC_Processing_Delay);
	Simulator->AddObject(rdma_network);

	auto* host_nic = new Communication_Components::RDMANIC("Host.RDMANIC", rdma_network);
	Simulator->AddObject(host_nic);
	auto* dpu_nic = new Communication_Components::RDMANIC("DPU.RDMANIC", rdma_network);
	Simulator->AddObject(dpu_nic);
	host_nic->SetTargetNIC(dpu_nic);
	dpu_nic->SetTargetNIC(host_nic);

	// ---- 2. backend SSD array, each with its own device-resident FTL --------
	DeviceParameterSet backend_ssd_parameters = parameters.SSD_Device_Configuration;
	const uint16_t backend_queue_depth = SplitFTLComponents::ResolveBackendQueueDepth(
		parameters.DPU_Configuration.Backend_Queue_Depth);
	/* N-32.  An NVMe submission ring reserves one slot to tell full from empty --
	 * NVME_SQ_FULL is `tail + 1 == head` -- so its usable capacity is depth - 1 and
	 * a depth of 1 can hold nothing at all.  Configured with 1, every backend queue
	 * reported itself permanently full, no command was ever submitted, and the run
	 * still exited 0: measured at 64 host requests generated and 0 serviced, with
	 * no flash traffic on any backend.  Refused explicitly rather than producing a
	 * successful-looking run that did nothing. */
	/* Both fetch windows must be positive.  Zero would mean a consumer that may
	 * never have a command in progress, which is not a slow device but a stopped
	 * one; it is refused rather than quietly turned into 1 or into the default.
	 * A value of 1 is legal and stays legal -- the defect was 1 as an unintended
	 * shipped default, never 1 as a deliberate choice. */
	if (parameters.DPU_Configuration.Queue_Fetch_Size == 0) {
		PRINT_ERROR(mode_name << ": the DPU Queue_Fetch_Size is 0, so the DPU could never have a "
			<< "command in progress. It must be at least 1.")
	}
	if (parameters.SSD_Device_Configuration.Queue_Fetch_Size == 0) {
		PRINT_ERROR(mode_name << ": the backend SSD Queue_Fetch_Size is 0, so a backend could never "
			<< "have a command in progress. It must be at least 1.")
	}
	if (backend_queue_depth < 2) {
		PRINT_ERROR(mode_name << ": Backend_Queue_Depth is " << backend_queue_depth
			<< ", but an NVMe submission ring reserves one slot to distinguish full from empty, so "
			<< "its usable capacity is one less than its depth. A depth of 1 can never accept a "
			<< "command. Use 2 or more.")
	}
	backend_ssd_parameters.IO_Queue_Depth = backend_queue_depth;

	std::vector<SSD_Components::HostInterfaceBase*> backend_ssd_interfaces;
	SSDDevice** backend_ssds = new SSDDevice * [parameters.SSD_Device_Count];
	for (unsigned int i = 0; i < parameters.SSD_Device_Count; i++) {
		/* `single_input_stream`: the backend registers exactly one stream below, so it
		 * is dimensioned for one.  `streamConfigs` is still the HOST's flow list and
		 * still defines the process-wide host address view, unchanged. */
		backend_ssds[i] = buildSSDDevice(backend_ssd_parameters, streamConfigs, "SSDDevice_" + std::to_string(i),
			seed_cursor, /*single_input_stream*/ true);
		backend_ssd_interfaces.push_back(backend_ssds[i]->GetHostInterface());
	}
	if (backend_ssd_interfaces.size() != parameters.SSD_Device_Count) {
		PRINT_ERROR(mode_name << ": built " << backend_ssd_interfaces.size() << " backend interfaces "
			<< "for " << parameters.SSD_Device_Count << " configured backends.")
	}

	/* N-29: aggregate capacity is read only NOW.  A backend's logical capacity is
	 * not known until one has been built -- buildSSDDevice is what calls
	 * LogicalAddressPartitioningUnit::AllocateLogicalAddressForFlows, and before
	 * that the partition reports zero.  buildSimpleSplitFTL used to read it at the
	 * top of the function, so it received 0: the DPU namespace became 0 and every
	 * backend's end LSA was computed as 0 - 1, underflowing an unsigned type.
	 * Nothing validated either, which is why it went unnoticed. */
	const LHA_type backend_capacity = Utils::LogicalAddressPartitioningUnit::GetTotalDeviceLhaCount();
	if (backend_capacity == 0) {
		PRINT_ERROR(mode_name << ": backend logical capacity is 0 after building "
			<< parameters.SSD_Device_Count << " backend SSD(s).")
	}
	/* With a stripe unit set, only whole units of each backend are addressable. */
	LHA_type striped_backend_capacity = backend_capacity;
	if (stripe_unit_sectors != 0) {
		striped_backend_capacity = (backend_capacity / (LHA_type)stripe_unit_sectors)
			* (LHA_type)stripe_unit_sectors;
		if (striped_backend_capacity == 0) {
			PRINT_ERROR(mode_name << ": Stripe_Unit_Sectors is " << stripe_unit_sectors << " sectors, "
				<< "but each backend SSD holds only " << backend_capacity << " logical blocks, so not "
				<< "even one stripe unit fits on a backend.")
		}
	}
	const LHA_type aggregate_capacity = striped_backend_capacity * (LHA_type)parameters.SSD_Device_Count;
	if (aggregate_capacity / (LHA_type)parameters.SSD_Device_Count != striped_backend_capacity) {
		PRINT_ERROR(mode_name << ": aggregate capacity overflows -- " << parameters.SSD_Device_Count
			<< " backends of " << backend_capacity << " logical blocks.")
	}
	for (auto& config : streamConfigs) {
		if (config.Address_Range_End > 0 && config.Address_Range_End >= aggregate_capacity) {
			PRINT_ERROR("Workload address range ends at " << config.Address_Range_End
				<< " but the " << mode_name << " aggregate namespace holds " << aggregate_capacity
				<< " logical blocks (" << parameters.SSD_Device_Count << " backends of "
				<< striped_backend_capacity << ").")
		}
	}

	// ---- 3. backend PCIe topology -------------------------------------------
	// backend_pcie_switches holds every PCIeSwitch built for this DPU -- one
	// shared switch for STAR, or one per backend for DEDICATED -- so there is
	// a single collection for DPUDevice to take ownership of either way (see
	// DPUDevice::SetFabric). These switches must be registered with the
	// simulator and stored somewhere past this function, or they would
	// leak unconditionally.
	std::vector<Communication_Components::PCIeLink*> backend_pcie_links;
	std::vector<Communication_Components::PCIeSwitch*> backend_pcie_switches;
	std::vector<Communication_Components::PCIeNode*> all_ssd_nodes(backend_ssd_interfaces.begin(), backend_ssd_interfaces.end());

	if (parameters.DPU_Configuration.Backend_PCIe_Topology == BackendPCIeTopology::STAR) {
		auto* shared_link = new Communication_Components::PCIeLink("DPU.BackendPCIeLink",
			nullptr, nullptr,
			parameters.DPU_Configuration.Backend_PCIe_Lane_Bandwidth,
			(int)parameters.DPU_Configuration.Backend_PCIe_Lane_Count,
			parameters.DPU_Configuration.Backend_PCIe_Propagation_Delay);
		backend_pcie_links.push_back(shared_link);
		auto* shared_switch = new Communication_Components::PCIeSwitch(shared_link, all_ssd_nodes);
		shared_link->SetPcieSwitch(shared_switch);
		backend_pcie_switches.push_back(shared_switch);
		Simulator->AddObject(shared_link);
	} else {
		for (unsigned int i = 0; i < parameters.SSD_Device_Count; i++) {
			auto* pcie_link = new Communication_Components::PCIeLink("DPU.BackendPCIeLink_" + std::to_string(i),
				nullptr, nullptr,
				parameters.DPU_Configuration.Backend_PCIe_Lane_Bandwidth,
				(int)parameters.DPU_Configuration.Backend_PCIe_Lane_Count,
				parameters.DPU_Configuration.Backend_PCIe_Propagation_Delay);
			std::vector<Communication_Components::PCIeNode*> node_vec{ backend_ssd_interfaces[i] };
			auto* pcie_switch = new Communication_Components::PCIeSwitch(pcie_link, node_vec);
			pcie_link->SetPcieSwitch(pcie_switch);
			backend_pcie_links.push_back(pcie_link);
			backend_pcie_switches.push_back(pcie_switch);
			Simulator->AddObject(pcie_link);
		}
	}

	for (unsigned int i = 0; i < parameters.SSD_Device_Count; i++) {
		Communication_Components::PCIeSwitch* sw = (parameters.DPU_Configuration.Backend_PCIe_Topology == BackendPCIeTopology::STAR)
			? backend_pcie_switches[0] : backend_pcie_switches[i];
		backend_ssds[i]->AttachToHost(sw, (uint16_t)i);
	}

	for (unsigned int i = 0; i < parameters.SSD_Device_Count; i++) {
		SSD_Components::HostInterfaceNVMe* nvme_hi = dynamic_cast<SSD_Components::HostInterfaceNVMe*>(backend_ssd_interfaces[i]);
		if (nvme_hi == nullptr) {
			PRINT_ERROR(mode_name << ": backend " << i << " does not present an NVMe host interface.")
		}
		nvme_hi->SetSplitFtlBackend(true);
		nvme_hi->SetSplitFtlStarCompletionRouting(
			parameters.DPU_Configuration.Backend_PCIe_Topology == BackendPCIeTopology::STAR);
		nvme_hi->CreateNewStream(IOFlowPriorityClass::Priority::URGENT, 0, backend_capacity - 1,
			NVMeSubmissionQueueMemoryBase(1), NVMeCompletionQueueMemoryBase(1));
	}

	// ---- 4. the DPU ----------------------------------------------------------
	auto* dpu = new SplitFTLComponents::DPUDevice("DPUDevice", dpu_nic);
	Simulator->AddObject(dpu);

	/* DPU DRAM staging, for EVERY policy.
	 *
	 * A DPU has DRAM whatever placement policy runs on it, so this is shared
	 * physical hardware and the placement policy has no say in whether it exists.
	 * It used to be attached only when the external name was SplitFTLSimple,
	 * which gave JBOF no DRAM timing, no write-back early acknowledgement and --
	 * least visibly -- no admission back-pressure at all, since
	 * DPUHostInterface::CanAcceptMoreUserIO defers to it and answers an
	 * unconditional `true` without one.  That asymmetry made any JBOF-versus-
	 * SplitFTL comparison a measurement of the DRAM model as much as of the
	 * policy.  Recorded as N-31 and resolved here.
	 *
	 * Despite the class name it is not a cache: no tags, no lookup, no hits or
	 * misses, no eviction, and it stores neither data nor mapping metadata.  It is
	 * a DRAM bandwidth/latency model, a write-back early-ACK model, and an
	 * in-flight-byte admission gate.  Its configuration and semantics are
	 * unchanged by this stage. */
	SplitFTLComponents::CacheMode dram_mode = SplitFTLComponents::CacheMode::WRITE_THROUGH_CACHE;
	if (parameters.DPU_Configuration.Data_Cache_Mode == "WRITE_BACK") {
		dram_mode = SplitFTLComponents::CacheMode::WRITE_BACK_CACHE;
	}
	auto* data_cache = new SplitFTLComponents::DataCache("DPU.DataCache",
		dram_mode,
		parameters.DPU_Configuration.Data_Cache_Capacity,
		parameters.DPU_Configuration.Data_Cache_DRAM_Row_Size,
		parameters.DPU_Configuration.Data_Cache_DRAM_Data_Rate,
		parameters.DPU_Configuration.Data_Cache_DRAM_Data_Busrt_Size,
		parameters.DPU_Configuration.Data_Cache_DRAM_tRCD,
		parameters.DPU_Configuration.Data_Cache_DRAM_tCL,
		parameters.DPU_Configuration.Data_Cache_DRAM_tRP);
	Simulator->AddObject(data_cache);

	auto* device_manager = new SplitFTLComponents::DeviceManager("DPU.DeviceManager",
		parameters.SSD_Device_Count,
		backend_ssd_interfaces,
		backend_pcie_links,
		parameters.DPU_Configuration.Backend_PCIe_Topology,
		parameters.DPU_Configuration.Backend_PCIe_Lane_Bandwidth,
		(int)parameters.DPU_Configuration.Backend_PCIe_Lane_Count,
		backend_queue_depth,
		parameters.DPU_Configuration.Backend_CQE_Processing_Delay);
	Simulator->AddObject(device_manager);

	auto* dpu_host_interface = new SplitFTLComponents::DPUHostInterface("DPU.HostInterface",
		aggregate_capacity,
		1024,
		1024,
		(unsigned int)streamConfigs.size(),
		/* Q-03: the DPU's OWN fetch window, not the backend SSDs'.  This used to read
		 * SSD_Device_Configuration.Queue_Fetch_Size, so the value that governs how
		 * many commands each backend SSD consumes also governed how many the DPU
		 * consumed from the host -- one knob for two unrelated devices.  Setting a
		 * backend SSD's window silently throttled the enclosure frontend. */
		parameters.DPU_Configuration.Queue_Fetch_Size,
		blocks_per_page,
		data_cache,
		parameters.SSD_Device_Configuration.NVMeFDPEnabled,
		parameters.DPU_Configuration.NVMeOF_Target_Processing_Delay,
		parameters.DPU_Configuration.NVMeOF_Target_Write_Processing_Delay,
		parameters.DPU_Configuration.NVMeOF_Write_Completion_Coalescing_Delay,
		(uint16_t)parameters.DPU_Configuration.NVMeOF_Write_Completion_Coalescing_Threshold,
		(uint16_t)parameters.DPU_Configuration.NVMeOF_Write_Completion_Coalescing_Min_InFlight);
	Simulator->AddObject(dpu_host_interface);

	/* The one argument that differs between the two external modes. */
	SplitFTLComponents::DpuPlacementPolicy* policy =
		new SplitFTLComponents::StripePlacementPolicy(parameters.SSD_Device_Count, mode_name,
			pages_per_stripe_unit);

	auto* engine = new SplitFTLComponents::DpuRequestEngine("DPU.HostFTL",
		parameters.SSD_Device_Count,
		blocks_per_page,
		backend_capacity,
		policy,
		device_manager,
		dpu_host_interface,
		data_cache,
		parameters.DPU_Configuration.DPU_Core_Count,
		parameters.DPU_Configuration.DPU_Processing_Time_Per_Fragment_ns,
		pages_per_stripe_unit);
	Simulator->AddObject(engine);

	// ---- 5. wire them together ----------------------------------------------
	dpu->AttachToNic(dpu_host_interface);
	dpu->SetHostInterface(dpu_host_interface);
	dpu->SetBackendSSDs(backend_ssds, parameters.SSD_Device_Count);
	dpu->SetFirmware(engine);
	/* Transfer ownership of every subsystem this function built
	 * that otherwise had no owner. backend_ssds, engine (via SetFirmware above) and the host
	 * interface (via SetHostInterface above) were already reachable from dpu;
	 * this adds the rest -- the DRAM staging cache, the backend-routing
	 * DeviceManager, and the RDMA/PCIe fabric -- so dpu now owns the complete
	 * constructed subsystem and ~DPUDevice() can release all of it. */
	dpu->SetDataCache(data_cache);
	dpu->SetDeviceManager(device_manager);
	dpu->SetFabric(rdma_network, host_nic, backend_pcie_links, backend_pcie_switches);
	dpu_host_interface->SetRDMANICForHostMessages(dpu_nic);
	dpu_host_interface->ConnectToUserRequestArrivedSignal(
		SplitFTLComponents::HostFTLBase::HandleUserRequestWithContext,
		engine);
	data_cache->SetUserRequestServicedTarget(dpu_host_interface);

	/* Printed only when a stripe unit is set, so the default line is unchanged. */
	std::string stripe_clause;
	if (stripe_unit_sectors != 0) {
		stripe_clause = ", stripe unit " + std::to_string(stripe_unit_sectors) + " sectors ("
			+ std::to_string(pages_per_stripe_unit) + " pages)";
	}
	PRINT_MESSAGE(mode_name << ": " << parameters.SSD_Device_Count << " backend SSDs, "
		<< dpu_page_size_in_byte << "-byte logical page (" << blocks_per_page
		<< " blocks)" << stripe_clause << ", aggregate namespace " << aggregate_capacity
		<< " logical blocks, policy "
		<< policy->Name() << ", DPU DRAM staging "
		<< (dram_mode == SplitFTLComponents::CacheMode::WRITE_BACK_CACHE ? "WRITE_BACK" : "WRITE_THROUGH")
		<< ".")
	return dpu;
}
