#ifndef SIMEVENT_H
#define SIMEVENT_H

#include "Sim_Defs.h"
#include "SimObject.h"

namespace MQSimEngine
{
	class SimObject;
	class SimEvent
	{
	public:
		SimEvent(sim_time_type fireTime, SimObject* targetObject, void* parameters = nullptr, int type = 0)
			: Fire_time(fireTime), Target_sim_object(targetObject), Parameters(parameters), Type(type), Next_event(nullptr), Ignore(false) {}
		sim_time_type Fire_time;
		SimObject* Target_sim_object;
		void* Parameters = nullptr;
		int Type;
		SimEvent* Next_event;//Used to store event list in the MQSim's engine
		bool Ignore;//If true, this event will not be executed
	};
}

#endif // !SIMEVENT_H
