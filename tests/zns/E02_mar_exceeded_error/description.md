# E02_mar_exceeded_error

**Implementation phase:** P7

Lower MOR and MAR to 2. Implicitly open zones 0 and 1, then close them (still active state), then attempt to open zone 2. Open must fail; MAR_Violations >= 1.
