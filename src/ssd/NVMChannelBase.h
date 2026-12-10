#ifndef NVMCHANNELBASE_H
#define NVMCHANNELBASE_H

namespace SSD_Components
{
	enum class BusChannelStatus { BUSY, IDLE };
	class NVMChannelBase
	{
	public:
		virtual ~NVMChannelBase() = default;
	};
}

#endif // !NVMCHANNELBASE_H
