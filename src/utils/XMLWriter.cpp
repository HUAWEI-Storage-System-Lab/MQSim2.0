#include "XMLWriter.h"
#include "../sim/Engine.h"

namespace Utils
{
	bool XmlWriter::Exists(const std::string fileName) {
		std::fstream checkFile(fileName);
		return checkFile.is_open();
	}
	
	bool XmlWriter::Open(const std::string strFile) {

		outFile.open(strFile);
		sink = outFile.is_open() ? static_cast<std::ostream*>(&outFile) : nullptr;
		if (IsOpen()) {
			Out() << "<?xml version=\"1.0\" encoding=\"us-ascii\"?>\n";
			indent = 0;
			openTags = 0;
			openElements = 0;

			return true;
		}

		return false;
	}
	
	/* Output into memory.  Emits the same prologue and resets the same counters
	 * Open() does, so the text differs from a file's only in where it lands. */
	bool XmlWriter::OpenString()
	{
		outString.str(std::string());
		outString.clear();
		sink = &outString;
		Out() << "<?xml version=\"1.0\" encoding=\"us-ascii\"?>\n";
		indent = 0;
		openTags = 0;
		openElements = 0;
		return true;
	}

	std::string XmlWriter::TakeString()
	{
		std::string text = outString.str();
		outString.str(std::string());
		outString.clear();
		if (sink == &outString) {
			sink = nullptr;
		}
		return text;
	}

	void XmlWriter::Close()
	{
		if (outFile.is_open()) {
			outFile.close();
		}
		sink = nullptr;
	}
	
	void XmlWriter::WriteOpenTag(const std::string openTag) {
		if (IsOpen()) {
			for (int i = 0; i < indent; i++) {
				Out() << "\t";
			}
			tempOpenTag.resize(openTags + 1);
			Out() << "<" << openTag << ">\n";
			tempOpenTag[openTags] = openTag;
			indent += 1;
			openTags += 1;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}
	
	void XmlWriter::WriteAttributeString(const std::string attribute_name, const std::string attribute_value)
	{
		if (IsOpen()) {
			for (int i = 0; i < indent + 1; i++) {
				Out() << "\t";
			}

			Out() << " <" << attribute_name + ">" + attribute_value + "</" << attribute_name + ">\n";
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}
	
	void XmlWriter::WriteCloseTag() {
		if (IsOpen()) {
			indent -= 1;
			for (int i = 0; i < indent; i++) {
				Out() << "\t";
			}
			Out() << "</" << tempOpenTag[openTags - 1] << ">\n";
			tempOpenTag.resize(openTags - 1);
			openTags -= 1;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}
	
	void XmlWriter::WriteStartElementTag(const std::string elementTag) {
		if (IsOpen()) {
			for (int i = 0; i < indent; i++) {
				Out() << "\t";
			}
			tempElementTag.resize(openElements + 1);
			tempElementTag[openElements] = elementTag;
			openElements += 1;
			Out() << "<" << elementTag;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}

	void XmlWriter::WriteEndElementTag()
	{
		if (IsOpen()) {
			Out() << "/>\n";
			tempElementTag.resize(openElements - 1);
			openElements -= 1;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}

	void XmlWriter::EndStartTagAsContainer()
	{
		if (!IsOpen()) {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
			return;
		}
		// Close the in-progress "<tag attr=..." with ">" and a newline. Then
		// promote the element from the start-element stack to the open-tag
		// stack so that subsequent children are tracked correctly and a
		// matching WriteCloseTag() emits "</tag>" against the right name.
		Out() << ">\n";
		tempOpenTag.resize(openTags + 1);
		tempOpenTag[openTags] = tempElementTag[openElements - 1];
		openTags += 1;
		indent += 1;
		tempElementTag.resize(openElements - 1);
		openElements -= 1;
	}

	void XmlWriter::WriteAttribute(const std::string outAttribute)
	{
		if (IsOpen()) {
			Out() << " " << outAttribute;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}

	void XmlWriter::WriteAttributeStringInline(const std::string attribute_name, const std::string attribute_value)
	{
		if (IsOpen()) {
			Out() << " ";
			Out() << attribute_name + "=\"" + attribute_value + "\"";
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}

	void XmlWriter::WriteString(const std::string outString)
	{
		if (IsOpen()) {
			Out() << ">" << outString;
		} else {
			PRINT_ERROR("The XML output file is closed. Unable to write to file");
		}
	}
}