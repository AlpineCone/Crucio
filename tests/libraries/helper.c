#include "helper.h"
int helperTwice(int x) { return x * 2; }
int helperOther(void) { return 3; }
/* What is above the small result in its register differs by system. */
signed char helperCut(int x) { return (signed char)x; }
unsigned short helperCutUnsigned(int x) { return (unsigned short)x; }
