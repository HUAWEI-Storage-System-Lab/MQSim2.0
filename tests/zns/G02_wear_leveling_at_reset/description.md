# G02_wear_leveling_at_reset

**Implementation phase:** P5

Reset-and-rewrite a single 'logical zone slot' many times. Because we implement coldest-block-first allocation at zone open, the spread of erase counts across all backing erase blocks must stay small (<=1 difference) after the burn-in.
