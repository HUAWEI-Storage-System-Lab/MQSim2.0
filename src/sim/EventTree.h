#ifndef EVENT_TREE_H
#define EVENT_TREE_H

#include "Sim_Defs.h"
#include "SimEvent.h"

namespace MQSimEngine
{
	class EventTreeNode
	{
	public:
		// key provided by the calling class
		sim_time_type Key;
		// the data or value associated with the key
		SimEvent* FirstSimEvent;
		SimEvent* LastSimEvent;
		// color - used to balance the tree
		/*RED = 0 , BLACK = 1;*/
		int Color;
		// left node 
		EventTreeNode* Left;
		// right node 
		EventTreeNode* Right;
		// parent node 
		EventTreeNode* Parent;

		EventTreeNode()
		{
			Color = 0;
			Left = nullptr;
			Right = nullptr;
			Parent = nullptr;
			FirstSimEvent = nullptr;
			LastSimEvent = nullptr;
		}
	};

	class EventTree
	{
	public:
		EventTree();
		~EventTree();

		// the number of nodes contained in the tree
		int Count;
		//  sentinelNode is convenient way of indicating a leaf node.
		static EventTreeNode* SentinelNode;
		void Add(sim_time_type key, SimEvent* data);
		void RotateLeft(EventTreeNode* x);
		void RotateRight(EventTreeNode* x);
		SimEvent* GetData(sim_time_type key);
		void InsertSimEvent(SimEvent* data);
		sim_time_type GetMinKey();
		SimEvent* GetMinValue();
		EventTreeNode* GetMinNode();
		void Remove(sim_time_type key);
		void Remove(EventTreeNode* node);
		void RemoveMin();
		void Clear();
	private:
		// the tree
		EventTreeNode* rbTree;
		// the node that was last found; used to optimize searches
		EventTreeNode* lastNodeFound;
		void restoreAfterInsert(EventTreeNode* x);
		void deleteEvent(EventTreeNode* z);
		void restoreAfterDelete(EventTreeNode* x);
	};
}

#endif // !EVENT_TREE_H
