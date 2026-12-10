#ifndef XMLWRITE_H
#define XMLWRITE_H

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace Utils
{
	class XmlWriter {
	public:
		bool Open(const std::string);
		/* Direct output into memory instead of a file, so a parameter set can be
		 * serialized and examined without writing anything to disk.  The emitted
		 * text is identical either way: every write below goes through Out(). */
		bool OpenString();
		std::string TakeString();
		void Close();
		bool Exists(const std::string);
		void WriteOpenTag(const std::string);
		void WriteCloseTag();
		void WriteStartElementTag(const std::string);
		void WriteEndElementTag();
		// Transition an in-progress "<tag attr=... attr=..." (started via
		// WriteStartElementTag + WriteAttributeStringInline calls) from a
		// self-closing element to a container: emits ">" + newline and pushes
		// the tag onto the open-tag stack so that subsequent children can be
		// written and WriteCloseTag will emit the matching "</tag>".
		void EndStartTagAsContainer();
		void WriteAttribute(const std::string);
		void WriteString(const std::string);
		void WriteAttributeString(const std::string attribute_name, const std::string attribute_value);
		void WriteAttributeStringInline(const std::string attribute_name, const std::string attribute_value);
	private:
		// The stream every write goes to: the file when Open() was used, the
		// in-memory buffer when OpenString() was used.  Null until one is called.
		std::ostream* sink = nullptr;
		bool IsOpen() const { return sink != nullptr; }
		std::ostream& Out() { return *sink; }
		std::ofstream outFile;
		std::ostringstream outString;
		int indent;
		int openTags;
		int openElements;
		std::vector<std::string> tempOpenTag;
		std::vector<std::string> tempElementTag;
	};
}

#endif // !XMLWRITE_H
