#ifndef FLASHPARAMETERSET_H
#define FLASHPARAMETERSET_H

#include "../../sim/Sim_Defs.h"
#include "../../nvm_chip/FlashMemory/FlashTypes.h"
#include "../../sim/ParameterSetBase.h"

class FlashParameterSet : ParameterSetBase
{
public:
	static Flash_Technology_Type Flash_Technology;
	static NVM::FlashMemory::Command_Suspension_Mode CMD_Suspension_Support;
	static sim_time_type Page_Read_Latency_LSB;
    static sim_time_type Page_Read_Latency_CSB1;
    static sim_time_type Page_Read_Latency_CSB2;
	static sim_time_type Page_Read_Latency_MSB;
	static sim_time_type Page_Program_Latency_LSB;
    static sim_time_type Page_Program_Latency_CSB1;
    static sim_time_type Page_Program_Latency_CSB2;
	static sim_time_type Page_Program_Latency_MSB;
	static bool One_Shot_Programming_Enabled;
	static sim_time_type One_Shot_Program_Latency;
	static sim_time_type Block_Erase_Latency;//Block erase latency in nano-seconds
	static unsigned int Block_PE_Cycles_Limit;
	static sim_time_type Suspend_Erase_Time;//in nano-seconds
	static sim_time_type Suspend_Program_Time;//in nano-seconds
	static unsigned int Die_No_Per_Chip;
	static unsigned int Plane_No_Per_Die;
	static unsigned int Block_No_Per_Plane;
	static unsigned int Page_No_Per_Block;//Page no per block
	static unsigned int Page_Capacity;//Flash page capacity in bytes
	static unsigned int Page_Metadat_Capacity;//Flash page metadata capacity in bytes
	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

#endif // !FLASHPARAMETERSET_H
