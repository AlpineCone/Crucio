#include "calls.h"

#include <stdio.h>

Four applyChange(Change change, Point point) { return change(point, 0.5); }

static Four spread(Point point, double factor) {
    return (Four){point.x * factor, point.y * factor, point.x + factor, point.y + factor};
}
static Four none(Point point, double factor) { return (Four){0, 0, 0, point.x + factor}; }
Change chooseChange(int which) { return which == 0 ? none : spread; }

static Point move(Point point, Direction by) { return (Point){point.x + (int)by.x, point.y + (int)by.z}; }
static Three next(Three three) {
    for (int i = 0; i < 3; ++i) {
        ++three.bytes[i];
    }
    return three;
}
struct Actions actionsOfC(void) { return (struct Actions){spread, move, next}; }

int64_t addPoints(int count, ...) {
    va_list list;
    va_start(list, count);
    int64_t sum = 0;
    for (int i = 0; i < count; ++i) {
        const Point point = va_arg(list, Point);
        const Four four = va_arg(list, Four);
        sum += point.x + 10 * point.y + (int64_t)four.d;
    }
    va_end(list);
    return sum;
}

FloatRow scaleRow(FloatRow row, float factor) { return row * factor; }
FloatRow twice(FloatRow (*change)(FloatRow, float), FloatRow row) { return change(change(row, 2), 3); }

// These are in calls.cru, which has types of its own for the same things.
struct Mixed { float x; int64_t number; char letter; };
struct Mixed mixedInCrucio(struct Mixed mixed, Point point, Four four);
typedef struct { __int128 number; } Wide;
Wide widened(__int128 number, Wide more);
_Float16 halved(_Float16 x);

int64_t callCrucio(void) {
    const struct Mixed mixed = mixedInCrucio((struct Mixed){1.5f, 1ll << 40, 'a'}, (Point){1, 2}, (Four){1, 2, 3, 4});
    if (mixed.x != 13.0f || mixed.number != (1ll << 40) + 1 || mixed.letter != 'b') {
        return 1;
    }
    const __int128 big = (__int128)5 << 100;
    if (widened(big, (Wide){7}).number != big + 7) {
        return 2;
    }
    return halved((_Float16)3) == (_Float16)1.5 ? 0 : 3;
}

struct Pair { int64_t first, second; };
struct Pair makePair(int64_t first, int64_t second) { return (struct Pair){first, second}; }
int64_t sumOfPair(struct Pair pair) { return pair.first + pair.second; }
