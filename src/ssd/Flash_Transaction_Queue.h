#ifndef FLASH_TRANSACTION_QUEUE_H
#define FLASH_TRANSACTION_QUEUE_H

#include <list>
#include <string>
#include "NVMTransactionFlash.h"
#include "QueueProbe.h"
#include "../sim/SimReporter.h"

namespace SSD_Components
{
	class Flash_Transaction_Queue : public std::list<NVMTransactionFlash*>, public MQSimEngine::SimReporter
	{
	public:
		Flash_Transaction_Queue();
		Flash_Transaction_Queue(std::string id);
		void SetId(std::string id);
		void push_back(NVMTransactionFlash* const&);
		void PushFront(NVMTransactionFlash* const&);
		std::list<NVMTransactionFlash*>::iterator Insert(list<NVMTransactionFlash*>::iterator position, NVMTransactionFlash* const& transaction);
		void Remove(NVMTransactionFlash* const& transaction);
		void Remove(std::list<NVMTransactionFlash*>::iterator const& itr_pos);
		void PopFront();
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter);
	private:
		std::string id;
		QueueProbe RequestQueueProbe;
	};
}

#endif // !FLASH_TRANSACTION_QUEUE_H
