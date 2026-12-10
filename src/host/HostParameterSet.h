#ifndef HOSTPARAMETERSET_H
#define HOSTPARAMETERSET_H

#include <vector>
#include "../sim/ParameterSetBase.h"
#include "IOFlows/IOFlowParameterSet.h"

class HostParameterSet : public ParameterSetBase
{
public:
	static double PCIe_Lane_Bandwidth;//uint is GB/s
	static unsigned int PCIe_Lane_Count;
	static sim_time_type SATA_Processing_Delay;//The overall hardware and software processing delay to send/receive a SATA message in nanoseconds
	static bool Enable_ResponseTime_Logging;
	/* One row per completed host request: arrival, enqueue, completion, both latency
	 * components, LBA, sector count and type. The period-averaged log above cannot say
	 * when an INDIVIDUAL request finished, which is what a per-request latency needs.
	 * Default false, and with it false nothing opens, nothing is written, and no
	 * behaviour changes. */
	static bool Enable_PerRequest_Logging;
	static sim_time_type ResponseTime_Logging_Period_Length;
	static std::vector<IOFlowParameterSet*> IO_Flow_Definitions;
	static std::string Input_file_path;//This parameter is not serialized. This is used to inform the Host_System class about the input file path.

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

#endif // !HOSTPARAMETERSET_H
