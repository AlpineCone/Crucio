// Structs and other values by value, in all directions.
#ifndef CALLS_H
#define CALLS_H
#include <stdarg.h>
#include <stdint.h>

typedef struct { int32_t x, y; } Point;
typedef struct { double a, b, c, d; } Four;
typedef struct { uint8_t bytes[3]; } Three;
typedef struct { float x, y, z; } Direction;
typedef Four (*Change)(Point point, double factor);
struct Actions { Change change; Point (*move)(Point, Direction); Three (*next)(Three); };

// In calls.c.
Four applyChange(Change change, Point point);
Change chooseChange(int which);
struct Actions actionsOfC(void);
int64_t addPoints(int count, ...);
typedef float FloatRow __attribute__((vector_size(16)));
FloatRow scaleRow(FloatRow row, float factor);
FloatRow twice(FloatRow (*change)(FloatRow, float), FloatRow row);

static inline Point swapped(Point point) { return (Point){point.y, point.x}; }
static inline Point apply(Point (*change)(Point), Point point) { return change(point); }
#endif
