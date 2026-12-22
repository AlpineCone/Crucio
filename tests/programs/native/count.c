#include "table.h"
int32_t counter = 5;
const int32_t steps[3] = {1, 2, 3};
extern int32_t crucioTwice(int32_t x);
Vector scale(Vector v, double by) { return (Vector){v.x * by, v.y * by}; }
int32_t countUp(void) { return ++counter; }
int32_t callBack(int32_t x) { return crucioTwice(x) + 1; }
