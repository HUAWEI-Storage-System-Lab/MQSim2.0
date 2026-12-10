#ifndef STORAGEPARAMETERSET_H
#define STORAGEPARAMETERSET_H

#include "../sim/ParameterSetBase.h"
#include "../ssd/DeviceParameterSet.h"
#include "../split_ftl/DPUParameterSet.h"

/***********************************************************************
This is an important parameter that defines the type of the storage system
 - SingleSSD: Just a single SSD connected to the host via a host interface
 - JBOF: Just a bunch of flash type of storage, where there is a group of
   SSDs that share the connection to the host system
 - SplitFTL: This is an SplitFTL scenario with a DPU device running the 
   HostFTL and an array of SSD devices each controlled by its DeviceFTL 
*/
enum class StorageSubsystemType { SingleSSD, JBOF, SimpleSplitFTL };

class StorageSubsystemParameterSet : public ParameterSetBase
{
public:
	static unsigned int SSD_Device_Count;
	static DeviceParameterSet SSD_Device_Configuration;
	static DPUParameterSet DPU_Configuration;
	static StorageSubsystemType StorageType;
	
	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<>* node);
};

#endif // !STORAGEPARAMETERSET_H