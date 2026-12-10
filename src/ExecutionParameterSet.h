#ifndef EXECUTIONPARAMETERSET_H
#define EXECUTIONPARAMETERSET_H

#include <vector>
#include "sim/ParameterSetBase.h"
#include "storage_subsystem/StorageSubsystemParameterSet.h"
#include "host/HostParameterSet.h"

class ExecutionParameterSet : public ParameterSetBase
{
public:
	static HostParameterSet Host_Configuration;
	static StorageSubsystemParameterSet Storage_Subsystem_Configuration;

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

#endif // !EXECUTIONPARAMETERSET_H
