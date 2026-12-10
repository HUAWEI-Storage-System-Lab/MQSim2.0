# E01_mor_lru_implicit_close

**Implementation phase:** P7

Lower MOR to 2. Implicitly open three zones in order (each by writing one page). The first opened zone must transition IMP_OPEN -> CLOSED via the implicit-close mechanism. Total_Implicit_Closes >= 1.
