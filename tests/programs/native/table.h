#ifndef TABLE_H
#define TABLE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/// Implemented in C++. C and Crucio see only pointers.
typedef struct Table Table;
Table* tableCreate(void);
void tableAdd(Table* table, const char* key, int32_t value);
int32_t tableSum(const Table* table);
void tableDestroy(Table* table);

/// Implemented in C.
extern int32_t counter;
extern const int32_t steps[3];
typedef struct { double x, y; } Vector;
typedef struct { int32_t length; } Header;
Vector scale(Vector v, double by);
int32_t countUp(void);
int32_t callBack(int32_t x);
#ifdef __cplusplus
}
#endif
#endif
