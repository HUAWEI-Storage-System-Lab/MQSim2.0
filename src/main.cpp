#include <iostream>
#include <fstream>
#include <sstream>
#include <ctime>
#include <string>
#include <cstring>
#include "ssd/SSD_Defs.h"
#include "ExecutionParameterSet.h"
#include "ssd/SSDDevice.h"
#include "host/IOFlows/IOFlowParameterSetKvGen.h"
#include "host/IOFlows/IOFlowParameterSetMoe.h"
#include "host/IOFlows/IOFlowParameterSetMultiProducerSynthetic.h"
#include "host/HostSystem.h"
#include "storage_subsystem/StorageSubsystemBuilder.h"
#include "utils/rapidxml/rapidxml.hpp"
#include "utils/DistributionTypes.h"
#include "utils/PhysicalConfigDigest.h"
#include "ssd/DeviceParameterSet.h"
#include "ssd/PslcCapacityModel.h"
#include "nvm_chip/FlashMemory/FlashParameterSet.h"

using namespace std;


void command_line_args(char* argv[], string& input_file_path, string& workload_file_path)
{

	for (int arg_cntr = 1; arg_cntr < 5; arg_cntr++) {
		string arg = argv[arg_cntr];

		char file_path_switch[] = "-i";
		if (arg.compare(0, strlen(file_path_switch), file_path_switch) == 0) {
			input_file_path.assign(argv[++arg_cntr]);
			//cout << input_file_path << endl;
			continue;
		}

		char workload_path_switch[] = "-w";
		if (arg.compare(0, strlen(workload_path_switch), workload_path_switch) == 0) {
			workload_file_path.assign(argv[++arg_cntr]);
			//cout << workload_file_path << endl;
			continue;
		}
	}
}

void read_configuration_parameters(const string ssd_config_file_path, ExecutionParameterSet* exec_params)
{
	ifstream ssd_config_file;
	ssd_config_file.open(ssd_config_file_path.c_str());

	if (!ssd_config_file) {
		PRINT_MESSAGE("The specified SSD configuration file does not exist.")
		PRINT_MESSAGE("Using MQSim's default configuration.")
		PRINT_MESSAGE("Writing the default configuration parameters to the expected configuration file.")

		Utils::XmlWriter xmlwriter;
		string tmp;
		xmlwriter.Open(ssd_config_file_path.c_str());
		exec_params->SerializeToXml(xmlwriter);
		xmlwriter.Close();
		PRINT_MESSAGE("[====================] Done!\n")
	} else {
		//Read input workload parameters
		string line((std::istreambuf_iterator<char>(ssd_config_file)),
			std::istreambuf_iterator<char>());
		ssd_config_file >> line;
		if (line.compare("USE_INTERNAL_PARAMS") != 0) {
			rapidxml::xml_document<> doc;    // character type defaults to char
			char* temp_string = new char[line.length() + 1];
			strcpy(temp_string, line.c_str());
			doc.parse<0>(temp_string);
			rapidxml::xml_node<> *mqsim_config = doc.first_node("Execution_Parameter_Set");
			if (mqsim_config != nullptr) {
				// ExecutionParameterSet has no non-static data members (see
				// ExecutionParameterSet.h): DeserializeFromXml's only effect is
				// populating its static Host_Configuration/Storage_Subsystem_
				// Configuration members, which the caller's own exec_params
				// reads afterward regardless of instance identity. A local,
				// automatic-storage instance is therefore sufficient -- no
				// heap allocation, and nothing to leak or delete.
				ExecutionParameterSet local_exec_params;
				local_exec_params.DeserializeFromXml(mqsim_config);
			} else {
				PRINT_MESSAGE("Error in the SSD configuration file!")
				PRINT_MESSAGE("Using MQSim's default configuration.")
			}
			delete[] temp_string;
		} else {
			PRINT_MESSAGE("Using MQSim's default configuration.");
			PRINT_MESSAGE("Writing the default configuration parameters to the expected configuration file.");

			Utils::XmlWriter xmlwriter;
			string tmp;
			xmlwriter.Open(ssd_config_file_path.c_str());
			exec_params->SerializeToXml(xmlwriter);
			xmlwriter.Close();
			PRINT_MESSAGE("[====================] Done!\n")
		}
	}

	ssd_config_file.close();
}

std::vector<std::vector<IOFlowParameterSet*>*>* read_workload_definitions(const string workload_defs_file_path)
{
	std::vector<std::vector<IOFlowParameterSet*>*>* io_scenarios = new std::vector<std::vector<IOFlowParameterSet*>*>;

	ifstream workload_defs_file;
	workload_defs_file.open(workload_defs_file_path.c_str());
	bool use_default_workloads = true;
	if (!workload_defs_file) {
		PRINT_MESSAGE("The specified workload definition file does not exist!");
		PRINT_MESSAGE("Using MQSim's default workload definitions.");
		PRINT_MESSAGE("Writing the default workload definitions to the expected workload definition file.");
		PRINT_MESSAGE("[====================] Done!\n");
	} else {
		string line((std::istreambuf_iterator<char>(workload_defs_file)), std::istreambuf_iterator<char>());
		if (line.compare("USE_INTERNAL_PARAMS") != 0) {
			rapidxml::xml_document<> doc;
			// character type defaults to char
			char* temp_string = new char[line.length() + 1];
			strcpy(temp_string, line.c_str());
			doc.parse<0>(temp_string);
			rapidxml::xml_node<> *mqsim_io_scenarios = doc.first_node("MQSim_IO_Scenarios");
			if (mqsim_io_scenarios != nullptr) {
				for (auto xml_io_scenario = mqsim_io_scenarios->first_node("IO_Scenario"); xml_io_scenario; xml_io_scenario = xml_io_scenario->next_sibling("IO_Scenario")) {
					std::vector<IOFlowParameterSet*>* scenario_definition = new std::vector<IOFlowParameterSet*>;
					for (auto flow_def = xml_io_scenario->first_node(); flow_def; flow_def = flow_def->next_sibling()) {
						IOFlowParameterSet* flow = nullptr;
						if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_Synthetic") == 0) {
							flow = new IOFlowParameterSetSynthetic;
							((IOFlowParameterSetSynthetic*)flow)->DeserializeFromXml(flow_def);
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_Trace_Based") == 0) {
							flow = new IOFlowParameterSetTraceBased;
							((IOFlowParameterSetTraceBased*)flow)->DeserializeFromXml(flow_def);
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_KvGen") == 0) {
							flow = new IOFlowParameterSetKvGen;
							((IOFlowParameterSetKvGen*)flow)->DeserializeFromXml(flow_def);
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_Moe") == 0) {
							flow = new IOFlowParameterSetMoe;
							((IOFlowParameterSetMoe*)flow)->DeserializeFromXml(flow_def);
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_KV_Session") == 0) {
							flow = new IOFlowParameterSetKVSession;
							((IOFlowParameterSetKVSession*)flow)->DeserializeFromXml(flow_def);
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_MultiProducer_Synthetic") == 0) {
							auto* mp = new IOFlowParameterSetMultiProducerSynthetic;
							mp->DeserializeFromXml(flow_def);
							flow = mp;
						} else if (strcmp(flow_def->name(), "IO_Flow_Parameter_Set_ZNS_Synthetic") == 0) {
							// Workload XML -> in-memory *parameter set* (not a SimObject IO flow).
							// HostSystem.cpp constructs the runtime IOFlowZNS from Flow_Type::ZNS_SYNTHETIC.
							auto* zns = new IOFlowParameterSetZNS;
							zns->DeserializeFromXml(flow_def);
							/* Host ZNS writes must be sequential within a zone, so the host
							 * address generator is pinned to STREAMING whatever the workload
							 * asked for.  This used to happen silently, discarding a
							 * configured value with no diagnostic; it now says so.  Which
							 * zones PRECONDITIONING populates is a separate decision and is
							 * NOT overridden -- see ZNS_Preconditioning_Distribution. */
							if (zns->Address_Distribution != Utils::Address_Distribution_Type::STREAMING) {
								PRINT_MESSAGE("[ZNS] <Address_Distribution> is pinned to STREAMING for a "
									"ZNS flow, because host writes must be sequential within a zone; the "
									"configured value is not used for host address generation. Use "
									"<ZNS_Preconditioning_Distribution> to choose which zones "
									"preconditioning populates.");
							}
							zns->Address_Distribution = Utils::Address_Distribution_Type::STREAMING;
							auto round_up_pow2 = [](uint64_t v) -> uint64_t {
								if (v <= 1) return 1;
								uint64_t p = 1;
								while (p < v) p <<= 1;
								return p;
							};
							const uint64_t zone_cap_sectors =
								(uint64_t)DeviceParameterSet::ZNS_Stripe_Channels *
								DeviceParameterSet::ZNS_Stripe_Chips *
								DeviceParameterSet::ZNS_Stripe_Dies *
								DeviceParameterSet::ZNS_Stripe_Planes *
								DeviceParameterSet::ZNS_Blocks_Per_Zone *
								FlashParameterSet::Page_No_Per_Block *
								(FlashParameterSet::Page_Capacity / SECTOR_SIZE_IN_BYTE);
							const uint64_t zone_size_sectors = round_up_pow2(zone_cap_sectors);
							zns->Streaming_Start_LBA_Override_Set = true;
							zns->Streaming_Start_LBA_Override = (uint64_t)zns->ZNS_Starting_Zone_Id * zone_size_sectors;
							PRINT_MESSAGE("[ZNS] IO_Flow_Parameter_Set_ZNS_Synthetic: "
								"STREAMING start pinned to zone " << zns->ZNS_Starting_Zone_Id
								<< " (LBA " << zns->Streaming_Start_LBA_Override
								<< "), active_zones=" << zns->ZNS_Active_Zones << ".");
							flow = zns;
						} else {
							PRINT_MESSAGE("[warn] unknown IO flow type '" << flow_def->name() << "'; skipping.");
							continue;
						}
						scenario_definition->push_back(flow);
					}
					io_scenarios->push_back(scenario_definition);
					use_default_workloads = false;
				}
			} else {
				PRINT_MESSAGE("Error in the workload definition file!");
				PRINT_MESSAGE("Using MQSim's default workload definitions.");
				PRINT_MESSAGE("Writing the default workload definitions to the expected workload definition file.");
				PRINT_MESSAGE("[====================] Done!\n");
			}
			// rapidxml parses in place: every node under doc/mqsim_io_scenarios
			// holds pointers into temp_string's own buffer, so it cannot be
			// freed until every xml_node read above has been used -- i.e. not
			// before this point.
			delete[] temp_string;
		}
	}

	if (use_default_workloads) {
		std::vector<IOFlowParameterSet*>* scenario_definition = new std::vector<IOFlowParameterSet*>;
		IOFlowParameterSetSynthetic* io_flow_1 = new IOFlowParameterSetSynthetic;
		io_flow_1->Stream_Details.Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::WRITE_CACHE;
		io_flow_1->Type = Flow_Type::SYNTHETIC;
		io_flow_1->Priority_Class = IOFlowPriorityClass::HIGH;
		io_flow_1->Stream_Details.Channel_No = 8;
		io_flow_1->Stream_Details.Channel_IDs = new flash_channel_ID_type[8];
		io_flow_1->Stream_Details.Channel_IDs[0] = 0; io_flow_1->Stream_Details.Channel_IDs[1] = 1; io_flow_1->Stream_Details.Channel_IDs[2] = 2; io_flow_1->Stream_Details.Channel_IDs[3] = 3;
		io_flow_1->Stream_Details.Channel_IDs[4] = 4; io_flow_1->Stream_Details.Channel_IDs[5] = 5; io_flow_1->Stream_Details.Channel_IDs[6] = 6; io_flow_1->Stream_Details.Channel_IDs[7] = 7;
		io_flow_1->Stream_Details.Chip_No = 4;
		io_flow_1->Stream_Details.Chip_IDs = new flash_chip_ID_type[4];
		io_flow_1->Stream_Details.Chip_IDs[0] = 0; io_flow_1->Stream_Details.Chip_IDs[1] = 1; io_flow_1->Stream_Details.Chip_IDs[2] = 2; io_flow_1->Stream_Details.Chip_IDs[3] = 3;
		io_flow_1->Stream_Details.Die_No = 2;
		io_flow_1->Stream_Details.Die_IDs = new flash_die_ID_type[2];
		io_flow_1->Stream_Details.Die_IDs[0] = 0; io_flow_1->Stream_Details.Die_IDs[1] = 1;
		io_flow_1->Stream_Details.Plane_No = 2;
		io_flow_1->Stream_Details.Plane_IDs = new flash_plane_ID_type[2];
		io_flow_1->Stream_Details.Plane_IDs[0] = 0; io_flow_1->Stream_Details.Plane_IDs[1] = 1;
		io_flow_1->Stream_Details.Initial_Occupancy_Percentage = 50;
		io_flow_1->Working_Set_Percentage = 85;
		io_flow_1->Synthetic_Generator_Type = Utils::Request_Generator_Type::QUEUE_DEPTH;
		io_flow_1->Read_Percentage = 100;
		io_flow_1->Address_Distribution = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
		io_flow_1->Percentage_of_Hot_Region = 0;
		io_flow_1->Generated_Aligned_Addresses = true;
		io_flow_1->Address_Alignment_Unit = 16;
		io_flow_1->Request_Size_Distribution = Utils::Request_Size_Distribution_Type::FIXED;
		io_flow_1->Average_Request_Size = 8;
		io_flow_1->Variance_Request_Size = 0;
		io_flow_1->Seed = 12344;
		io_flow_1->Average_No_of_Reqs_in_Queue = 2;
		io_flow_1->Bandwidth = 262144;
		io_flow_1->Stop_Time = 1000000000;
		io_flow_1->Total_Requests_To_Generate = 0;
		io_flow_1->FDPReclaimGroupIdentifier = 0;
		io_flow_1->FDPPlacementHandle = 0;
		scenario_definition->push_back(io_flow_1);

		IOFlowParameterSetSynthetic* io_flow_2 = new IOFlowParameterSetSynthetic;
		io_flow_2->Stream_Details.Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::WRITE_CACHE;
		io_flow_2->Type = Flow_Type::SYNTHETIC;
		io_flow_2->Priority_Class = IOFlowPriorityClass::HIGH;
		io_flow_2->Stream_Details.Channel_No = 8;
		io_flow_2->Stream_Details.Channel_IDs = new flash_channel_ID_type[8];
		io_flow_2->Stream_Details.Channel_IDs[0] = 0; io_flow_2->Stream_Details.Channel_IDs[1] = 1; io_flow_2->Stream_Details.Channel_IDs[2] = 2; io_flow_2->Stream_Details.Channel_IDs[3] = 3;
		io_flow_2->Stream_Details.Channel_IDs[4] = 4; io_flow_2->Stream_Details.Channel_IDs[5] = 5; io_flow_2->Stream_Details.Channel_IDs[6] = 6; io_flow_2->Stream_Details.Channel_IDs[7] = 7;
		io_flow_2->Stream_Details.Chip_No = 4;
		io_flow_2->Stream_Details.Chip_IDs = new flash_chip_ID_type[4];
		io_flow_2->Stream_Details.Chip_IDs[0] = 0; io_flow_2->Stream_Details.Chip_IDs[1] = 1; io_flow_2->Stream_Details.Chip_IDs[2] = 2; io_flow_2->Stream_Details.Chip_IDs[3] = 3;
		io_flow_2->Stream_Details.Die_No = 2;
		io_flow_2->Stream_Details.Die_IDs = new flash_die_ID_type[2];
		io_flow_2->Stream_Details.Die_IDs[0] = 0; io_flow_2->Stream_Details.Die_IDs[1] = 1;
		io_flow_2->Stream_Details.Plane_No = 2;
		io_flow_2->Stream_Details.Plane_IDs = new flash_plane_ID_type[2];
		io_flow_2->Stream_Details.Plane_IDs[0] = 0; io_flow_2->Stream_Details.Plane_IDs[1] = 1;
		io_flow_2->Stream_Details.Initial_Occupancy_Percentage = 50;
		io_flow_2->Working_Set_Percentage = 85;
		io_flow_2->Synthetic_Generator_Type = Utils::Request_Generator_Type::QUEUE_DEPTH;
		io_flow_2->Read_Percentage = 100;
		io_flow_2->Address_Distribution = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
		io_flow_2->Percentage_of_Hot_Region = 0;
		io_flow_2->Generated_Aligned_Addresses = true;
		io_flow_2->Address_Alignment_Unit = 16;
		io_flow_2->Request_Size_Distribution = Utils::Request_Size_Distribution_Type::FIXED;
		io_flow_2->Average_Request_Size = 8;
		io_flow_2->Variance_Request_Size = 0;
		io_flow_2->Seed = 6533;
		io_flow_2->Average_No_of_Reqs_in_Queue = 2;
		io_flow_2->Bandwidth = 131072;
		io_flow_2->Stop_Time = 1000000000;
		io_flow_2->Total_Requests_To_Generate = 0;
		io_flow_2->FDPReclaimGroupIdentifier = 0;
		io_flow_2->FDPPlacementHandle = 0;
		scenario_definition->push_back(io_flow_2);

		io_scenarios->push_back(scenario_definition);

		PRINT_MESSAGE("Writing default workload parameters to the expected input file.")

		Utils::XmlWriter xmlwriter;
		string tmp;
		xmlwriter.Open(workload_defs_file_path.c_str());
		tmp = "MQSim_IO_Scenarios";
		xmlwriter.WriteOpenTag(tmp);
		tmp = "IO_Scenario";
		xmlwriter.WriteOpenTag(tmp);

		io_flow_1->SerializeToXml(xmlwriter);
		io_flow_2->SerializeToXml(xmlwriter);

		xmlwriter.WriteCloseTag();
		xmlwriter.WriteCloseTag();
		xmlwriter.Close();
	}
	workload_defs_file.close();

	return io_scenarios;
}

static void PrintQuiescenceDiagnostics(StorageSubsystem* ss);

void collect_results(StorageSubsystem* ss, HostSystem& host, const char* output_file_path)
{
	Utils::XmlWriter xmlwriter;
	xmlwriter.Open(output_file_path);

	std::string tmp("MQSim_Results");
	xmlwriter.WriteOpenTag(tmp);

	/* RUN PROVENANCE.  Which physical configuration this run resolved -- the
	 * effective parameter set, not the input document -- so two results can be
	 * told apart, or told to be the same device, without comparing XML files.
	 * Observational only: nothing below is read by the simulator, and the
	 * element is emitted after every simulation decision has already been made. */
	{
		StorageSubsystemParameterSet physical_parameters;
		const std::string canonical = Utils::CanonicalPhysicalConfig(physical_parameters);
		xmlwriter.WriteStartElementTag(std::string("Physical_Configuration_Provenance"));
		xmlwriter.WriteAttributeStringInline("Digest", Utils::ConfigFingerprint(canonical));
		xmlwriter.WriteAttributeStringInline("Digest_Algorithm", Utils::PHYSICAL_CONFIG_DIGEST_ALGORITHM);
		xmlwriter.WriteAttributeStringInline("Schema_Version", Utils::PHYSICAL_CONFIG_SCHEMA_VERSION);
		xmlwriter.WriteAttributeStringInline("Scope", "storage-subsystem-parameter-set");
		/* M1.2c.  Human-legible ONFI summary alongside the opaque digest, so a
		 * run's effective ONFI configuration can be read without decoding the
		 * hash: revision, interface family, protocol mode, timing mode,
		 * resolved nominal rate, effective timing parameters, and the source
		 * of every vendor-defined/overridden value (requirement 5's full
		 * list). Strictly conditional on Flash_Comm_Protocol=NVLPDDR4, matching
		 * DeviceParameterSet::SerializeToXml's own rule: several existing tests
		 * (test_t3_physical_config_digest.py and others) match this element
		 * with a pattern requiring it to self-close immediately after Scope,
		 * so a legacy run -- meaning every run that predates this checkpoint,
		 * and every Flash_Comm_Protocol=NVDDR2 run from here on -- must emit
		 * exactly the four attributes it always has. */
		if (DeviceParameterSet::Flash_Comm_Protocol == SSD_Components::ONFI_Protocol::NVLPDDR4) {
			xmlwriter.WriteAttributeStringInline("ONFI_Revision",
				SSD_Components::ONFITiming::RevisionName(DeviceParameterSet::Onfi_Revision));
			xmlwriter.WriteAttributeStringInline("ONFI_Interface_Family", "NV_LPDDR4");
			xmlwriter.WriteAttributeStringInline("ONFI_Protocol_Mode",
				SSD_Components::ONFITiming::ProtocolModeName(DeviceParameterSet::Onfi_Protocol_Mode));
			xmlwriter.WriteAttributeStringInline("ONFI_Timing_Mode",
				std::to_string(DeviceParameterSet::Onfi_Timing_Mode));
			SSD_Components::ONFITimingMode resolved_mode;
			if (SSD_Components::ONFITiming::ModeInfo(DeviceParameterSet::Onfi_Timing_Mode, resolved_mode)) {
				xmlwriter.WriteAttributeStringInline("ONFI_Resolved_Rate_MTps",
					std::to_string(resolved_mode.Rate_MTps));
			}
			/* M1.3.  SCA's effective timing parameters and their sourcing are
			 * NOT the Conventional profile's fields: calling
			 * BuildConventionalProfile here for an SCA run would silently
			 * report constants (t_CS, t_ADL, ...) that the SCA dispatch path
			 * never actually reads, which is exactly the kind of misleading
			 * provenance this element exists to prevent. */
			/* M1.4d.  Both already resolved (reference default or explicit
			 * override) by DeviceParameterSet::ValidateAndAbortOnError,
			 * which always runs before this provenance block. */
			xmlwriter.WriteAttributeStringInline("ONFI_Address_Cycles_Source",
				std::string("column=") + (DeviceParameterSet::Onfi_Column_Address_Cycles_Seen ? "USER_OVERRIDE" : "REFERENCE_DEFAULT")
				+ ",row=" + (DeviceParameterSet::Onfi_Row_Address_Cycles_Seen ? "USER_OVERRIDE" : "REFERENCE_DEFAULT"));
			if (DeviceParameterSet::Onfi_Protocol_Mode == SSD_Components::ONFI_Protocol_Mode::SCA) {
				const SSD_Components::SCATimingProfile effective = SSD_Components::ONFITiming::BuildSCAProfile(
					DeviceParameterSet::Onfi_Timing_Mode,
					DeviceParameterSet::Onfi_Column_Address_Cycles, DeviceParameterSet::Onfi_Row_Address_Cycles);
				std::ostringstream effective_params;
				effective_params << "t_CELCLK=" << effective.t_CELCLK
					<< ",CAPacketTime=" << effective.CAPacketTime_ns
					<< ",t_DBSY=" << effective.t_DBSY << ",t_CDL=" << effective.t_CDL
					<< ",ReadDataOutSetupTime=" << effective.ReadDataOutSetupTime
					<< ",ReadCANDTime1=" << effective.ReadCANDTime[1]
					<< ",ProgramCANDTime1=" << effective.ProgramCANDTime[1]
					<< ",EraseCANDTime1=" << effective.EraseCANDTime[1]
					<< ",SuspendCANDTime=" << effective.SuspendCANDTime
					<< ",ReadColumnChangeTime=" << effective.ReadColumnChangeTime_ns
					<< ",ProgramConfirmTime=" << effective.ProgramConfirmTime_ns
					<< ",SCETime=" << effective.SCETime_ns
					<< ",SCTTime=" << effective.SCTTime_ns
					<< ",ReadProgramPacketCount=" << effective.ReadProgramPacketCount
					<< ",EraseResolvedPacketCount=" << effective.EraseResolvedPacketCount
					<< ",ColumnChangeResolvedPacketCount=" << effective.ColumnChangeResolvedPacketCount;
				xmlwriter.WriteAttributeStringInline("ONFI_Effective_Timing_Parameters", effective_params.str());
				xmlwriter.WriteAttributeStringInline("ONFI_Parameter_Sourcing",
					SSD_Components::ONFITiming::DescribeSCAParameterSourcing(
						DeviceParameterSet::Onfi_Column_Address_Cycles, DeviceParameterSet::Onfi_Row_Address_Cycles,
						DeviceParameterSet::Onfi_Column_Address_Cycles_Seen, DeviceParameterSet::Onfi_Row_Address_Cycles_Seen));
			} else {
				const SSD_Components::ONFIConventionalTimingProfile effective = SSD_Components::ONFITiming::BuildConventionalProfile(
					DeviceParameterSet::Onfi_Revision, DeviceParameterSet::Onfi_Timing_Mode, DeviceParameterSet::Onfi_Overrides,
					DeviceParameterSet::Onfi_Column_Address_Cycles, DeviceParameterSet::Onfi_Row_Address_Cycles);
				std::ostringstream effective_params;
				effective_params << "t_RC=" << effective.t_RC << ",t_DSC=" << effective.t_DSC
					<< ",t_DBSY=" << effective.t_DBSY << ",t_CS=" << effective.t_CS << ",t_RR=" << effective.t_RR
					<< ",t_WB=" << effective.t_WB << ",t_WC=" << effective.t_WC << ",t_ADL=" << effective.t_ADL
					<< ",t_CALS=" << effective.t_CALS << ",t_DQSRE=" << effective.t_DQSRE << ",t_RPRE=" << effective.t_RPRE
					<< ",t_RHW=" << effective.t_RHW << ",t_CCS=" << effective.t_CCS << ",t_WPST=" << effective.t_WPST
					<< ",t_WPSTH=" << effective.t_WPSTH
					<< ",ReadProgramPacketCount=" << effective.ReadProgramPacketCount
					<< ",EraseResolvedPacketCount=" << effective.EraseResolvedPacketCount;
				xmlwriter.WriteAttributeStringInline("ONFI_Effective_Timing_Parameters", effective_params.str());
				xmlwriter.WriteAttributeStringInline("ONFI_Parameter_Sourcing",
					SSD_Components::ONFITiming::DescribeParameterSourcing(
						DeviceParameterSet::Onfi_Revision, DeviceParameterSet::Onfi_Overrides,
						DeviceParameterSet::Onfi_Column_Address_Cycles, DeviceParameterSet::Onfi_Row_Address_Cycles,
						DeviceParameterSet::Onfi_Column_Address_Cycles_Seen, DeviceParameterSet::Onfi_Row_Address_Cycles_Seen));
			}
		}
		/* M2.2 Checkpoint 1 (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md Sec 5.3).
		 * A sibling block, gated on pSLC_Enabled specifically -- NOT nested
		 * inside the NVLPDDR4 conditional above, since pSLC is orthogonal to
		 * ONFI (an SLC/NVDDR2 device can enable pSLC too). Resolved values are
		 * all USER_STATED (D5 permits no implicit default for the four
		 * mandatory fields); Resolved_Blocks_Per_Plane and Host_Visible_Capacity_Pages
		 * are DERIVED. */
		if (DeviceParameterSet::pSLC_Enabled) {
			// Recomputed directly from configuration (the same pure function
			// DeviceParameterSet::ValidateAndAbortOnError already called to
			// validate this exact configuration) rather than reached through
			// the live object graph: StorageSubsystem is also the base for
			// split_ftl/DPU configurations with multiple backend devices, and
			// this capacity figure is a deterministic function of config
			// alone, so recomputing it here cannot diverge from what the
			// device actually built -- it is the SAME computation, not a
			// second, independently-derived one.
			const unsigned int plane_count = DeviceParameterSet::Flash_Channel_Count * DeviceParameterSet::Chip_No_Per_Channel
				* DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip * DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die;
			const SSD_Components::PslcCapacity::EffectiveCapacity cap = SSD_Components::PslcCapacity::ComputeEffectiveCapacity(
				DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane, DeviceParameterSet::Flash_Parameters.Page_No_Per_Block,
				plane_count, DeviceParameterSet::pSLC_Reservation_Percent, DeviceParameterSet::Flash_Parameters.Flash_Technology,
				DeviceParameterSet::Overprovisioning_Ratio);
			// Physical_Configuration_Provenance is otherwise a flat,
			// attribute-only, self-closing element (several existing tests,
			// e.g. test_t3_physical_config_digest.py, match it as such) --
			// EndStartTagAsContainer transitions its still-open start tag into
			// a container so this nested child can be written, and the outer
			// WriteCloseTag below (not WriteEndElementTag) emits the matching
			// "</Physical_Configuration_Provenance>" instead of self-closing it.
			xmlwriter.EndStartTagAsContainer();
			xmlwriter.WriteStartElementTag(std::string("pSLC_Configuration_Provenance"));
			xmlwriter.WriteAttributeStringInline("Reservation_Percent", std::to_string(DeviceParameterSet::pSLC_Reservation_Percent));
			xmlwriter.WriteAttributeStringInline("Resolved_Blocks_Per_Plane", std::to_string(cap.reservedBlocksPerPlane));
			xmlwriter.WriteAttributeStringInline("Read_Latency_ns", std::to_string(DeviceParameterSet::pSLC_Read_Latency_ns));
			xmlwriter.WriteAttributeStringInline("Program_Latency_ns", std::to_string(DeviceParameterSet::pSLC_Program_Latency_ns));
			xmlwriter.WriteAttributeStringInline("Erase_Latency_ns", std::to_string(DeviceParameterSet::pSLC_Erase_Latency_ns));
			xmlwriter.WriteAttributeStringInline("Max_Erase_Count", std::to_string(DeviceParameterSet::pSLC_Max_Erase_Count));
			xmlwriter.WriteAttributeStringInline("Fold_High_Watermark_Percent", std::to_string(DeviceParameterSet::pSLC_Fold_High_Watermark_Percent));
			xmlwriter.WriteAttributeStringInline("Fold_Low_Watermark_Percent", std::to_string(DeviceParameterSet::pSLC_Fold_Low_Watermark_Percent));
			xmlwriter.WriteAttributeStringInline("Foldback_Reserve_Blocks_Per_Plane", std::to_string(DeviceParameterSet::pSLC_Foldback_Reserve_Blocks_Per_Plane));
			xmlwriter.WriteAttributeStringInline("Host_Visible_Capacity_Pages", std::to_string(cap.hostVisibleLogicalPages));
			xmlwriter.WriteEndElementTag();
			xmlwriter.WriteCloseTag();
		} else {
			xmlwriter.WriteEndElementTag();
		}
	}

	host.ReportResultsInXML("", xmlwriter);
	ss->ReportResultsInXML("", xmlwriter);

	xmlwriter.WriteCloseTag();
	/* Flushed and closed here, unconditionally, before anything below can
	 * exit(1): PRINT_ERROR bypasses the stack unwind that would otherwise run
	 * this local xmlwriter's destructor, and without an explicit Close() the
	 * file was left truncated -- caught by the first strict-XML-parsing
	 * regression this reached (tests/zns/run_tests.py's F01, "unclosed token").
	 * The comment below promises the result document is "still written for
	 * forensic inspection"; this line is what makes that true. */
	xmlwriter.Close();

	std::vector<Host_Components::IOFlowBase*> IO_flows = host.GetIoFlows();
	/* A5.6 P6 terminal-state enforcement.  The simulation engine (sim/Engine.cpp)
	 * exits as soon as the event queue is empty -- that proves nothing is
	 * SCHEDULED, not that every admitted request REACHED a terminal state. A
	 * flow can still have requests it generated (submitted to the host) that
	 * were deferred and never fetched by the device, with nothing left able to
	 * retry the fetch (see docs/HostInterface_Backpressure_Deadlock_Analysis.md
	 * for the shape of this class of bug). Until now that silently produced an
	 * rc=0 "clean" run whose own result XML (Logical_Requests_Outstanding_At_End)
	 * already recorded the gap, but nothing read it. generated > serviced is
	 * exactly the signal: Total_Requests_To_Generate/Stop_Time only bound
	 * GENERATION, so a flow that intentionally generated fewer requests than
	 * some external expectation is fine -- every request it DID generate must
	 * still be serviced, independent of why generation itself stopped. The
	 * comparison is deliberately one-directional (not !=): a scripted flow
	 * (IOFlowZNS's Zone_Mgmt_Script path) never increments
	 * GetGeneratedRequestCount() at all, so it legitimately reports
	 * generated=0 against a nonzero serviced count -- serviced > generated
	 * means this flow just doesn't track "generated" the same way, not that
	 * work was lost. Only serviced falling SHORT of generated is lost work. */
	std::string incomplete_flows;
	for (unsigned int stream_id = 0; stream_id < IO_flows.size(); stream_id++) {
		uint32_t generated = IO_flows[stream_id]->GetGeneratedRequestCount();
		uint32_t serviced = IO_flows[stream_id]->GetServicedRequestCount();
		cout << "Flow " << IO_flows[stream_id]->ID() << " - total requests generated: " << generated
			<< " total requests serviced:" << serviced << endl;
		cout << "                   - device response time: " << IO_flows[stream_id]->GetDeviceResponseTime() << " (us)"
			<< " end-to-end request delay:" << IO_flows[stream_id]->GetEndToEndRequestDelay() << " (us)" << endl;
		if (serviced < generated) {
			incomplete_flows += " " + IO_flows[stream_id]->ID() + "(generated=" + std::to_string(generated)
				+ ",serviced=" + std::to_string(serviced) + ")";
		}
	}
	if (!incomplete_flows.empty()) {
		PrintQuiescenceDiagnostics(ss);
		PRINT_ERROR("Simulation reached a quiescent state (empty event queue) with requests that were "
			"generated but never reached a terminal state -- this is lost admitted work, not an "
			"intentional stop. The result XML above was still written for forensic inspection. "
			"Affected flow(s):" << incomplete_flows)
	}
}

/* M5 Phase 2 (occ50 accounting).  "An empty event queue alone does NOT prove
 * a legitimate capacity limit" -- so this walks every plane's actual state
 * at the exact moment the quiescence diagnostic above fires, instead of
 * inferring a reason from the empty queue alone. Read-only: calls only
 * const/diagnostic accessors added for this purpose, never anything that
 * could alter dispatch, admission, or timing. Scoped to SSDDevice with a
 * PageLevel address-mapping unit (what every occ50/occ90 KvGen fixture
 * uses); any other topology (JBOF/SplitFTL, Hybrid/ZNS mapping) reports
 * that this detailed dump does not apply to it rather than printing
 * misleading zeros. */
/* M5 Phase 2.  The host-interface layer's own fetch/defer backpressure
 * (see docs/HostInterface_Backpressure_Deadlock_Analysis.md) can strand a
 * request that was counted as "generated" (IOFlowBase::STAT_generated_
 * request_count increments at SUBMISSION, in IOFlowKvGen::submitIoRequest
 * and its siblings, before any fetch/defer decision) without it ever
 * reaching the FTL/AMU layer the plane-level diagnostic above inspects --
 * so a request stuck here would be invisible to that diagnostic entirely.
 * Read-only: GetInputStream/GetInputStreamManager/HasPendingStream are all
 * pre-existing accessors; nothing here is written. */
static void PrintHostInterfaceBacklog(SSD_Components::HostInterfaceBase* hi)
{
	if (hi == nullptr) {
		return;
	}
	SSD_Components::InputStreamManagerNVMe* mgr = dynamic_cast<SSD_Components::InputStreamManagerNVMe*>(hi->GetInputStreamManager());
	if (mgr == nullptr) {
		cout << "Host-interface diagnostics: not an NVMe input stream manager; "
			"detailed backlog accounting is not available for it." << endl;
		return;
	}
	size_t total_backlog = 0, total_waiting = 0, total_in_progress = 0;
	for (size_t stream_id = 0; stream_id < mgr->GetInputStreamCount(); stream_id++) {
		SSD_Components::InputStreamNVMe* stream = dynamic_cast<SSD_Components::InputStreamNVMe*>(mgr->GetInputStream((stream_id_type)stream_id));
		if (stream == nullptr) {
			continue;
		}
		total_backlog += stream->Submission_backlog;
		total_waiting += stream->Waiting_user_requests.size();
		total_in_progress += stream->InProgressRequests;
		if (stream->Submission_backlog > 0 || !stream->Waiting_user_requests.empty() || stream->InProgressRequests > 0) {
			cout << "  stream[" << stream_id << "]: Submission_backlog=" << stream->Submission_backlog
				<< " Waiting_user_requests=" << stream->Waiting_user_requests.size()
				<< " InProgressRequests=" << stream->InProgressRequests << endl;
		}
	}
	cout << "Host-interface diagnostics (device-wide):" << endl;
	cout << "  total Submission_backlog (fetched-but-never-admitted commands): " << total_backlog << endl;
	cout << "  total Waiting_user_requests (admitted, not yet device-completed): " << total_waiting << endl;
	cout << "  total InProgressRequests (device-side in-flight slots in use): " << total_in_progress << endl;
	cout << "  a pending stream is still registered for retry: " << (mgr->HasPendingStream() ? "YES" : "NO") << endl;
	cout << "  CanAcceptMoreUserIO() right now: " << (hi->CanAcceptMoreUserIO() ? "TRUE" : "FALSE") << endl;
}

static void PrintQuiescenceDiagnostics(StorageSubsystem* ss)
{
	PrintHostInterfaceBacklog(ss->GetHostInterface());

	SSDDevice* dev = dynamic_cast<SSDDevice*>(ss);
	if (dev == nullptr) {
		cout << "Quiescence diagnostics: topology is not a single SSDDevice; "
			"detailed per-plane accounting is not available for it." << endl;
		return;
	}
	SSD_Components::FTL* ftl = dynamic_cast<SSD_Components::FTL*>(dev->GetFirmware());
	if (ftl == nullptr || ftl->Address_Mapping_Unit == nullptr || ftl->GC_and_WL_Unit == nullptr || ftl->BlockManager == nullptr) {
		cout << "Quiescence diagnostics: device firmware is not a fully constructed FTL; "
			"detailed per-plane accounting is not available for it." << endl;
		return;
	}

	size_t total_overfull_reads = 0, total_overfull_writes = 0;
	size_t planes_with_overfull_work = 0;
	size_t planes_below_threshold_no_victim = 0;
	size_t planes_below_threshold_with_victim = 0;
	unsigned int gc_threshold = ftl->GC_and_WL_Unit->GetMinimumNumberOfFreeBlocksBeforeGC();
	unsigned int max_ongoing = ftl->GC_and_WL_Unit->MaxOngoingGcReqsPerPlane();

	for (unsigned int ch = 0; ch < DeviceParameterSet::Flash_Channel_Count; ch++) {
		for (unsigned int chip = 0; chip < DeviceParameterSet::Chip_No_Per_Channel; chip++) {
			for (unsigned int die = 0; die < FlashParameterSet::Die_No_Per_Chip; die++) {
				for (unsigned int plane = 0; plane < FlashParameterSet::Plane_No_Per_Die; plane++) {
					NVM::FlashMemory::PhysicalPageAddress addr(ch, chip, die, plane, 0, 0);
					std::pair<size_t, size_t> counts = ftl->Address_Mapping_Unit->OverfullPendingTransactionCounts(addr);
					unsigned int free_pool = ftl->BlockManager->GetPoolSize(addr);
					bool has_victim = ftl->GC_and_WL_Unit->HasEligibleGcVictim(addr);

					if (counts.first > 0 || counts.second > 0) {
						planes_with_overfull_work++;
						total_overfull_reads += counts.first;
						total_overfull_writes += counts.second;
						cout << "  plane[" << ch << "," << chip << "," << die << "," << plane << "]:"
							<< " overfull_reads=" << counts.first
							<< " overfull_writes=" << counts.second
							<< " free_block_pool=" << free_pool
							<< " gc_threshold=" << gc_threshold
							<< " has_eligible_victim=" << (has_victim ? "YES" : "NO")
							<< endl;
						/* M5 Phase 2 (precise block-state breakdown).  Why
						 * has_eligible_victim is NO: direct block-by-block
						 * census, not inferred from the aggregate predicate
						 * alone. Read-only, diagnostic only. */
						SSD_Components::PlaneBookKeepingType* pbke = ftl->BlockManager->GetPlaneBookkeepingEntry(addr);
						unsigned int n_full_no_garbage = 0, n_full_has_garbage = 0;
						unsigned int n_not_full = 0, n_frontier = 0;
						for (unsigned int bid = 0; bid < FlashParameterSet::Block_No_Per_Plane; bid++) {
							const SSD_Components::BlockPoolSlotType& b = pbke->Blocks[bid];
							bool is_frontier = false;
							for (unsigned int g = 0; g < pbke->AllocationGroupCount; g++) {
								if (pbke->Data_wf[g] == &b || pbke->GC_wf[g] == &b || pbke->Translation_wf[g] == &b) {
									is_frontier = true;
									break;
								}
							}
							if (is_frontier) { n_frontier++; continue; }
							if (b.Current_page_write_index != FlashParameterSet::Page_No_Per_Block) { n_not_full++; continue; }
							if (b.Invalid_page_count > 0) { n_full_has_garbage++; } else { n_full_no_garbage++; }
						}
						cout << "    block census: frontier=" << n_frontier
							<< " not_full_not_frontier=" << n_not_full
							<< " full_with_garbage=" << n_full_has_garbage
							<< " full_all_valid_no_garbage=" << n_full_no_garbage
							<< " free=" << free_pool << endl;
					}
					if (free_pool < gc_threshold) {
						if (has_victim) {
							planes_below_threshold_with_victim++;
						} else {
							planes_below_threshold_no_victim++;
						}
					}
				}
			}
		}
	}

	size_t barrier_and_cmt_waiters = ftl->Address_Mapping_Unit->TotalBarrierAndCmtWaiterCount();

	cout << "Quiescence diagnostics (device-wide):" << endl;
	cout << "  planes with parked overfull transactions: " << planes_with_overfull_work
		<< " (reads=" << total_overfull_reads << " writes=" << total_overfull_writes << ")" << endl;
	cout << "  transactions waiting for a CMT slot / LPA barrier / MVPN barrier: "
		<< barrier_and_cmt_waiters << endl;
	cout << "  max_ongoing_gc_reqs_per_plane=" << max_ongoing
		<< " gc_threshold(free blocks)=" << gc_threshold << endl;
	cout << "  planes below GC threshold WITH an eligible victim right now: "
		<< planes_below_threshold_with_victim << endl;
	cout << "  planes below GC threshold with NO eligible victim right now: "
		<< planes_below_threshold_no_victim << endl;
}

void print_help()
{
	cout << "MQSim - SSD simulator with both NVMe and SATA host interface behavior, see ReadMe.md for details" << endl <<
		"Standalone Usage:" << endl <<
		"./MQSim [-i path/to/config/file] [-w path/to/workload/file]" << endl;
}

int main(int argc, char* argv[])
{
	string ssd_config_file_path, workload_defs_file_path;
	if (argc != 5) {
		// MQSim expects 2 arguments: 1) the path to the SSD configuration definition file, and 2) the path to the workload definition file
		PRINT_MESSAGE("Wrong input parameters!")
		print_help();
		return 1;
	}

	command_line_args(argv, ssd_config_file_path, workload_defs_file_path);

	ExecutionParameterSet* exec_params = new ExecutionParameterSet;
	read_configuration_parameters(ssd_config_file_path, exec_params);
	// Validate device-level parameters before we touch the workload. The check
	// only does heavy lifting for ZNS mode, but its early position means a misconfigured
	// ZNS config aborts cleanly before we have to parse (potentially ZNS-only) workload XML.
	DeviceParameterSet::ValidateAndAbortOnError();

	/* The M2.2 Checkpoint-1 temporary workload-execution gate (which exited
	 * here on pSLC_Enabled=true) is REMOVED as of the M2.5 correctness
	 * closure. Host-write pSLC routing, fold-back reclamation with
	 * autonomous (self-rearming) background progress, and the
	 * concurrency/barrier mechanisms it depends on are now implemented and
	 * regression-proven -- see docs/pslc/M2.5_CORRECTNESS_CLOSURE_REPORT.md
	 * for the evidence, including a real end-to-end CLI run (this exact
	 * code path, not a unit-test rig) on both QLC and TLC. */

	std::vector<std::vector<IOFlowParameterSet*>*>* io_scenarios = read_workload_definitions(workload_defs_file_path);

	int cntr = 1;
	for (auto io_scen = io_scenarios->begin(); io_scen != io_scenarios->end(); io_scen++, cntr++) {
		time_t start_time = time(0);
		char* dt = ctime(&start_time);
		PRINT_MESSAGE("MQSim started at " << dt)
		PRINT_MESSAGE("******************************")
		PRINT_MESSAGE("Executing scenario " << cntr << " out of " << io_scenarios->size() << " .......")

		//The simulator should always be reset, before starting the actual simulation
		Simulator->Reset();

		exec_params->Host_Configuration.IO_Flow_Definitions.clear();
		for (auto io_flow_def = (*io_scen)->begin(); io_flow_def != (*io_scen)->end(); io_flow_def++) {
			exec_params->Host_Configuration.IO_Flow_Definitions.push_back(*io_flow_def);
		}

		std::vector<StreamParameterSet> streamConfigs;
		for (size_t i = 0; i < exec_params->Host_Configuration.IO_Flow_Definitions.size(); i++)
			streamConfigs.push_back(exec_params->Host_Configuration.IO_Flow_Definitions.at(i)->Stream_Details);
		StorageSubsystem* storageSubsystem = StorageSubsystemBuilder::BuildStorageSubsystem(&exec_params->Storage_Subsystem_Configuration, streamConfigs);//Create SSD_Device based on the specified parameters
		exec_params->Host_Configuration.Input_file_path = workload_defs_file_path.substr(0, workload_defs_file_path.find_last_of("."));//Create Host_System based on the specified parameters
		{
			ConsolePrint consolePrintTool(exec_params->Host_Configuration.IO_Flow_Definitions.size());
			HostSystem host(&exec_params->Host_Configuration, exec_params->Storage_Subsystem_Configuration.SSD_Device_Configuration.Enabled_Preconditioning, storageSubsystem, &consolePrintTool);
			host.AttachStorageSubsystem(storageSubsystem);

			Simulator->StartSimulation();

			time_t end_time = time(0);
			dt = ctime(&end_time);
			PRINT_MESSAGE("MQSim finished at " << dt)
			uint64_t duration = (uint64_t)difftime(end_time, start_time);
			PRINT_MESSAGE("Total simulation time: " << duration / 3600 << ":" << (duration % 3600) / 60 << ":" << ((duration % 3600) % 60))
			PRINT_MESSAGE("");

			PRINT_MESSAGE("Writing results to output file .......");
			collect_results(storageSubsystem, host, (workload_defs_file_path.substr(0, workload_defs_file_path.find_last_of(".")) + "_scenario_" + std::to_string(cntr) + ".xml").c_str());
		} // Destroy host-side borrowers before the storage subsystem.
		
		delete storageSubsystem;
		for (auto io_flow_def = (*io_scen)->begin(); io_flow_def != (*io_scen)->end(); io_flow_def++) {
			delete* io_flow_def;
		}
		delete* io_scen;
	}

	delete io_scenarios;
	delete exec_params;
    cout << "Simulation complete; Press any key to exit." << endl;

	cin.get(); // Disable if you prefer batch runs

	return 0;
}
