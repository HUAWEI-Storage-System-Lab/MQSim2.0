#include "Flash_Transaction_Queue.h"

namespace SSD_Components
{
	Flash_Transaction_Queue::Flash_Transaction_Queue() {}

	Flash_Transaction_Queue::Flash_Transaction_Queue(std::string id) : id(id)
	{
	}

	void Flash_Transaction_Queue::SetId(std::string id)
	{
		this->id = id;
	}

	void Flash_Transaction_Queue::push_back(NVMTransactionFlash* const& transaction)
	{
		RequestQueueProbe.EnqueueRequest(transaction);
		return list<NVMTransactionFlash*>::push_back(transaction);
	}

	void Flash_Transaction_Queue::PushFront(NVMTransactionFlash* const& transaction)
	{
		RequestQueueProbe.EnqueueRequest(transaction);
		return list<NVMTransactionFlash*>::push_front(transaction);
	}

	std::list<NVMTransactionFlash*>::iterator Flash_Transaction_Queue::Insert(list<NVMTransactionFlash*>::iterator position, NVMTransactionFlash* const& transaction)
	{
		RequestQueueProbe.EnqueueRequest(transaction);
		return list<NVMTransactionFlash*>::insert(position, transaction);
	}

	void Flash_Transaction_Queue::Remove(NVMTransactionFlash* const& transaction)
	{
		RequestQueueProbe.DequeueRequest(transaction);
		return list<NVMTransactionFlash*>::remove(transaction);
	}

	void Flash_Transaction_Queue::Remove(std::list<NVMTransactionFlash*>::iterator const& itr_pos)
	{
		RequestQueueProbe.DequeueRequest(*itr_pos);
		list<NVMTransactionFlash*>::erase(itr_pos);
	}

	void Flash_Transaction_Queue::PopFront()
	{
		RequestQueueProbe.DequeueRequest(this->front());
		list<NVMTransactionFlash*>::pop_front();
	}

	void Flash_Transaction_Queue::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
		std::string tmp = name_prefix;
		xmlwriter.WriteStartElementTag(tmp);

		std::string attr = "Name";
		std::string val = id;
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "No_Of_Transactions_Enqueued";
		val = std::to_string(RequestQueueProbe.NRequests());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "No_Of_Transactions_Dequeued";
		val = std::to_string(RequestQueueProbe.NDepartures());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Avg_Queue_Length";
		val = std::to_string(RequestQueueProbe.AvgQueueLength());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Max_Queue_Length";
		val = std::to_string(RequestQueueProbe.MaxQueueLength());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "STDev_Queue_Length";
		val = std::to_string(RequestQueueProbe.STDevQueueLength());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Avg_Transaction_Waiting_Time";
		val = std::to_string(RequestQueueProbe.AvgWaitingTime());
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Max_Transaction_Waiting_Time";
		val = std::to_string(RequestQueueProbe.MaxWaitingTime());
		xmlwriter.WriteAttributeStringInline(attr, val);

		xmlwriter.WriteEndElementTag();
	}
}
