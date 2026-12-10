#include "UserRequest.h"

namespace SSD_Components
{
	unsigned int UserRequest::lastId_ = 0;

	UserRequest::UserRequest()
	{
		ID = "" + std::to_string(lastId_++);
	}

    UserRequest::UserRequest(FDPPlacementIdentifierType fdpPlacementIdentifier)
        : fdpPlacementIdentifier(fdpPlacementIdentifier)
    {
        ID = "" + std::to_string(lastId_++);
    }
}
