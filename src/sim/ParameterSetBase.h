#ifndef PARAMETERSETBASE_H
#define PARAMETERSETBASE_H

#include "../utils/rapidxml/rapidxml.hpp"
#include "../utils/XMLWriter.h"

class ParameterSetBase
{
public:
	virtual ~ParameterSetBase() = default;
	virtual void SerializeToXml(Utils::XmlWriter& xmlwriter) = 0;
	virtual void DeserializeFromXml(rapidxml::xml_node<> *node) = 0;
};

#endif // !PARAMETERSETBASE_H
