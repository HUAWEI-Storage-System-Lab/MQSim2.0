#ifndef HOSTINTERFACENVMEPRIORITIES_H_
#define HOSTINTERFACENVMEPRIORITIES_H_

#include <stdexcept>

class IOFlowPriorityClass
{
public:
    enum Priority
    {
        URGENT = 0,
        HIGH = 1,
        MEDIUM = 2,
        LOW = 3,
        UNDEFINED = 10000
    };

    static const int NUMBER_OF_PRIORITY_LEVELS = 4;

    static int GetSchedulingWeight(Priority priority)
    {
        switch (priority)
        {
        case URGENT:
            return INT32_MAX;
        case HIGH:
            return 4;
        case MEDIUM:
            return 2;
        case LOW:
            return 1;
        default:
            return 0;
        }
    }

    static std::string ToString(Priority priority)
    {
        switch (priority)
        {
        case URGENT:
            return "URGENT";
        case HIGH:
            return "HIGH";
        case MEDIUM:
            return "MEDIUM";
        case LOW:
            return "LOW";
        default:
            return "";
        }
    }

    static std::string ToString(unsigned int priority)
    {
        return ToString(static_cast<IOFlowPriorityClass::Priority>(priority));
    }

    static Priority ToPriority(int priorityInt)
    {
        switch (priorityInt)
        {
        case 0:
            return URGENT;
        case 1:
            return HIGH;
        case 2:
            return MEDIUM;
        case 3:
            return LOW;
        default:
            throw std::invalid_argument("Priority level integer value");
        }
    }
};

#endif // !HOSTINTERFACENVMEPRIORITIES_H_