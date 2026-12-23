#include <stdint.h>
int32_t fromC = 100;
extern int32_t fromCrucio;
int32_t readNumber(void) { return fromCrucio + 100; }
