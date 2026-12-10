# D03_zasl_violation

**Implementation phase:** P4

Issue a Zone Append larger than ZASL. With ZASL = 128 KB = 256 sectors, submit a 257-sector append. Must error and increment ZASL_Violations.
