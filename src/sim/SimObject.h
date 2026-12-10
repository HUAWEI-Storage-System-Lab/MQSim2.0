#ifndef SIMOBJECT_H
#define SIMOBJECT_H

#include<string>
#include "SimEvent.h"

namespace MQSimEngine
{
	class SimEvent;
	class SimObject
	{
	public:
		SimObject(const sim_object_id_type &id)
		{
			_id = id;
			_triggersSetUp = false;
		}

		virtual ~SimObject() = default;

		sim_object_id_type ID()
		{
			return this->_id;
		}

		bool IsTriggersSetUp()
		{
			return _triggersSetUp;
		}

		//The Start function is invoked at the start phase of simulation to perform initialization
		virtual void StartSimulation() = 0;

		//The ValidateSimulationConfig function is invoked to check if the objected is correctly configured or not.
		virtual void ValidateSimulationConfig() = 0;

		//The object connects its internal functions to the outside triggering events from other objects
		virtual void SetupTriggers()
		{
			_triggersSetUp = true;
		}
		
		virtual void ExecuteSimulatorEvent(SimEvent*) = 0;
		 
	private:
		sim_object_id_type _id;
		bool _triggersSetUp;
	};
}

#endif // !SIMOBJECT_H
