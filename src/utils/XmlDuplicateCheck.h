#ifndef XMLDUPLICATECHECK_H
#define XMLDUPLICATECHECK_H

#include <cstring>
#include <set>
#include <string>

#include "../sim/Sim_Defs.h"
#include "rapidxml/rapidxml.hpp"

namespace Utils
{
	/* DUPLICATE SCALAR CONFIGURATION PARAMETERS.
	 *
	 * A configuration may name the same parameter twice.  The parsers are
	 * name-dispatch loops over a block's children, so the LAST occurrence wins --
	 * each match simply assigns over the previous one.  That behaviour is
	 * deliberate and is not changed here; what was missing is that it happened in
	 * silence, so a configuration carrying two different values for one parameter
	 * looked exactly like one carrying the winning value alone.
	 *
	 * WHAT COUNTS AS A DUPLICATE, and all three conditions must hold:
	 *
	 *   1. the element is an immediate child of the block being parsed;
	 *   2. the name appears more than once among those children;
	 *   3. the name is a RECOGNIZED SCALAR of that block -- a value the block's
	 *      own parser actually reads.
	 *
	 * The third condition is why the caller passes a name set rather than letting
	 * this function warn about anything repeated.  Without it the warning is wrong
	 * in three different ways: a repeated UNKNOWN element would be told that its
	 * "last occurrence takes precedence" when in truth no occurrence is read at
	 * all; a MISSPELLED parameter would be reported as though it had been
	 * understood; and a repeated STRUCTURAL BLOCK -- two <Device_Parameter_Set>
	 * elements -- would be described as a duplicated scalar parameter, which it is
	 * not.  Unknown and malformed elements keep whatever treatment their own
	 * parser already gave them; this function adds nothing to it.
	 *
	 * Anchoring on the node rather than on a name is what makes one name used in
	 * two different blocks -- Queue_Fetch_Size belongs to both the device and the
	 * DPU -- not a duplicate of anything.
	 *
	 * Intentionally repeated collections need no exclusion list: IO_Scenario, the
	 * per-scenario flow elements and Zone_Mgmt_Script/Op are not scalars of any
	 * block, so condition 3 rejects them.  They are also each walked by their own
	 * loop rather than by a DeserializeFromXml, so they never reach here at all.
	 *
	 * NO SUPPRESSION STATE.  An earlier version remembered warned (node, name)
	 * pairs for the lifetime of the process, so that a block scanned twice did not
	 * report twice.  That is gone.  The one place a node really was scanned twice
	 * -- the legacy layout, where stream fields sit directly under the flow
	 * element and StreamParameterSet reads that node after IOFlowParameterSet has
	 * -- is now prevented at the call site instead, by scanning only a block's own
	 * node.  So this function keeps nothing between calls, and no identity from
	 * one parse can suppress a warning in the next.  That matters: a node address
	 * is unique only while its document is alive, two documents parsed one after
	 * another can reuse the same memory, and an address-keyed registry would then
	 * silently swallow the second document's warning. */
	inline void WarnOnDuplicateXmlElements(const rapidxml::xml_node<>* node,
		const char* block_name, const std::set<std::string>& recognized_scalars)
	{
		if (node == nullptr) {
			return;
		}
		std::set<std::string> seen;
		std::set<std::string> warned;
		for (auto child = node->first_node(); child; child = child->next_sibling()) {
			const char* name = child->name();
			if (name == nullptr || name[0] == '\0') {
				continue;
			}
			const std::string element(name);
			if (recognized_scalars.find(element) == recognized_scalars.end()) {
				continue;                       // not a scalar this block reads
			}
			if (seen.insert(element).second) {
				continue;                       // first occurrence
			}
			/* Repeated.  Report it once however many times it recurs: a third and
			 * a fourth occurrence say nothing the second has not already said. */
			if (warned.insert(element).second) {
				PRINT_WARNING("Duplicate XML parameter '" << element << "' in '"
					<< (block_name != nullptr ? block_name : node->name())
					<< "'. The last occurrence takes precedence.")
			}
		}
	}
}

#endif // !XMLDUPLICATECHECK_H
