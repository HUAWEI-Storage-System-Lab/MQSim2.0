#ifndef SIMREPORTER_H
#define SIMREPORTER_H

#include "../utils/XMLWriter.h"
#include <string>

namespace MQSimEngine
{
	class SimReporter
	{
	public:
		virtual void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) = 0;
	};
}

#endif // !SIMREPORTER_H
