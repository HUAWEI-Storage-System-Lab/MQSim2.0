#include <cmath>
#include <stdexcept>
#include "QueueProbe.h"
#include "../sim/Engine.h"

namespace SSD_Components
{
	StateStatistics::StateStatistics()
	{
		this->nEnterances = 0;
		this->totalTime = 0;
	}

	QueueProbe::QueueProbe()
	{
		states.push_back(StateStatistics());
		statesEpoch.push_back(StateStatistics());
	}

	void QueueProbe::EnqueueRequest(NVMTransaction* transaction)
	{
		if (transaction == nullptr)
			PRINT_ERROR("Inserting a null object to queue!")

		auto inserted = currentObjectsInQueue.emplace(transaction, Simulator->Time());
		if (!inserted.second)
			throw std::logic_error("The same object was inserted into a queue more than once");
		nRequests++;
		nRequestsEpoch++;
		setCount(count + 1);
	}

	void QueueProbe::DequeueRequest(NVMTransaction* transaction)
	{
		nDepartures++;
		nDeparturesEpoch++;

		if (transaction == nullptr)
			throw std::logic_error("Object can not be null if accurateTimingEnabled=ture");
		auto entry = currentObjectsInQueue.find(transaction);
		if (entry == currentObjectsInQueue.end())
			throw std::logic_error("Removing an object that is not recorded in the queue probe");
		if (count == 0)
			throw std::logic_error("Queue probe count underflow");
		sim_time_type et = entry->second;
		currentObjectsInQueue.erase(entry);
		sim_time_type tc = Simulator->Time() - et;
		totalWaitingTime += tc;
		if (tc > maxWaitingTime)
			maxWaitingTime = tc;
		totalWaitingTimeEpoch += tc;
		setCount(count - 1);
	}

	void QueueProbe::setCount(unsigned int val)
	{
		sim_time_type n = Simulator->Time();
		states[count].totalTime += n - lastCountChange;
		statesEpoch[count].totalTime += n - lastCountChange;

		lastCountChange = n;
		count = val;
		if (count > maxQueueLength) {
			maxQueueLength = count;
		}
		while (count >= states.size()) {
			states.push_back(StateStatistics());
		}
		states[count].nEnterances++;
		while (count >= statesEpoch.size()) {
			statesEpoch.push_back(StateStatistics());
		}
		statesEpoch[count].nEnterances++;
	}

	void QueueProbe::ResetEpochStatistics()
	{
		nRequestsEpoch = 0;
		nDeparturesEpoch = 0;
		totalWaitingTimeEpoch = 0;
		epochStartTime = Simulator->Time();

		for(unsigned int i = 0; i < statesEpoch.size(); i++) {
			statesEpoch[i].totalTime = 0;
			statesEpoch[i].nEnterances = 0;
		}
	}

	void QueueProbe::Snapshot(std::string id, Utils::XmlWriter& writer)
	{
		writer.WriteStartElementTag(id + "_QueueProbe");
		writer.WriteAttributeString("MaxQueueLength", std::to_string(MaxQueueLength()));
		writer.WriteAttributeString("AvgQueueLength", std::to_string(AvgQueueLength()));
		writer.WriteAttributeString("MaxWaitingTime", std::to_string(MaxWaitingTime()));
		writer.WriteAttributeString("AvgWaitingTime", std::to_string(AvgWaitingTime()));
		writer.WriteAttributeString("NRequests", std::to_string(NRequests()));
		writer.WriteAttributeString("NDepartures", std::to_string(NDepartures()));
		for (unsigned int i = 0; i < states.size(); i++) {
			writer.WriteStartElementTag(id + "_Distribution");
			sim_time_type now = Simulator->Time();
			sim_time_type t = states[i].totalTime;
			if (count == i) {
				t += now - lastCountChange;
			}
			double r = (double)t / (double)(now - lastCountChangeReference);
			writer.WriteAttributeString("QueueLength", std::to_string(i));
			writer.WriteAttributeString("nEnterances", std::to_string(states[i].nEnterances));
			writer.WriteAttributeString("totalTime", std::to_string(t));
			writer.WriteAttributeString("totalTimeRatio", std::to_string(r));
			writer.WriteEndElementTag();
		}
		writer.WriteEndElementTag();//id + "_QueueProbe"
	}

	unsigned long QueueProbe::NRequests()
	{
		return nRequests;
	}

	unsigned long QueueProbe::NDepartures()
	{
		return nDepartures;
	}

	int QueueProbe::QueueLength()
	{
		return count;
	}

	std::vector<StateStatistics> QueueProbe::States()
	{
		return states;
	}

	unsigned int QueueProbe::MaxQueueLength()
	{
		return maxQueueLength;
	}

	double QueueProbe::AvgQueueLength()
	{
		sim_time_type sum = 0;
		for (unsigned int len = 0; len < states.size(); len++)
			sum += states[len].totalTime * len;
		return (double)sum / (double)Simulator->Time();
	}

	double QueueProbe::STDevQueueLength()
	{
		sim_time_type sum = 0;
		for (unsigned int len = 0; len < states.size(); len++) {
			sum += states[len].totalTime * len;
		}
		double mean = (double)sum / (double)Simulator->Time();
		double stdev = 0.0;
		for (unsigned int len = 0; len < states.size(); len++) {
			stdev += std::pow((double)states[len].totalTime * len / (double)Simulator->Time() - mean, 2);
		}

		return std::sqrt(stdev);
	}

	double QueueProbe::AvgQueueLengthEpoch()
	{
		sim_time_type sum = 0;
		for (unsigned int len = 0; len < states.size(); len++) {
			sum += statesEpoch[len].totalTime * len;
		}

		return (double)sum / (double)(Simulator->Time() - epochStartTime);
	}

	sim_time_type QueueProbe::MaxWaitingTime()
	{
		return maxWaitingTime / 1000;//convert nano-seconds to micro-seconds
	}

	sim_time_type QueueProbe::AvgWaitingTime()
	{
		if (nDepartures) {
			return (sim_time_type)((double)totalWaitingTime / (double)(nDepartures * 1000));//convert nano-seconds to micro-seconds
		}
		else {
			return 0;
		}
	}

	sim_time_type QueueProbe::AvgWaitingTimeEpoch()
	{
		if (nDeparturesEpoch) {
			return (sim_time_type)((double)totalWaitingTimeEpoch / (double)(nDeparturesEpoch * 1000));
		}
		else {
			return 0;
		}
	}

	sim_time_type QueueProbe::TotalWaitingTime()
	{
		return totalWaitingTime;
	}
}
